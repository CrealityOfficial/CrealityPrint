#include "DataDirectoryMigration.hpp"
#include "NozzlePreset.hpp"
#include <cassert>

#include "Config.hpp"
#include "Exception.hpp"
#include "Preset.hpp"
#include "PresetSyncUtils.hpp"
#include <optional>
#include "PresetBundle.hpp"
#include "AppConfig.hpp"

#ifdef _MSC_VER
    #define WIN32_LEAN_AND_MEAN
    #define NOMINMAX
    #include <Windows.h>
#endif /* _MSC_VER */

// instead of #include "slic3r/GUI/I18N.hpp" :
#ifndef L
// !!! If you needed to translate some string,
// !!! please use _L(string)
// !!! _() - is a standard wxWidgets macro to translate
// !!! L() is used only for marking localizable string
// !!! It will be used in "xgettext" to create a Locating Message Catalog.
#define L(s) s
#endif /* L */

#include <algorithm>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <boost/format.hpp>
#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/algorithm/string/predicate.hpp>
//BBS: add regex
#include <boost/algorithm/string/regex.hpp>

#include <boost/nowide/cenv.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/cstdio.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/property_tree/ini_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/locale.hpp>
#include <boost/log/trivial.hpp>

#include "libslic3r.h"
#include "Utils.hpp"
#include "Time.hpp"
#include "PlaceholderParser.hpp"
#include "libslic3r/GCode/Thumbnails.hpp"

using boost::property_tree::ptree;

namespace Slic3r {

static bool is_nozzle_parameter_schema_error(const std::string &message)
{
    return message.find("Invalid nozzle parameter schema:") != std::string::npos;
}

static void validate_preset_nozzle_parameter_table(DynamicPrintConfig &config, Preset::Type type)
{
    const auto *printer_types = config.option<ConfigOptionStrings>("printer_nozzle_types");
    const auto *filament_types = config.option<ConfigOptionStrings>("filament_nozzle_types");
    if (type == Preset::TYPE_PRINT && has_nozzle_type_parameters(config) &&
        (printer_types == nullptr || printer_types->empty()) &&
        (filament_types == nullptr || filament_types->empty())) {
        // A process preset must not keep shadows of material or machine values.
        config.erase("material_flow_dependent_temperature");
        config.erase("material_flow_temp_graph");
        config.erase("purge_in_prime_tower");
    }
    switch (type) {
    case Preset::TYPE_PRINTER:
        validate_nozzle_parameter_table(config, NozzleParameterTable::Printer);
        break;
    case Preset::TYPE_PRINT:
        validate_nozzle_parameter_table(config, NozzleParameterTable::Process);
        break;
    case Preset::TYPE_FILAMENT:
        validate_nozzle_parameter_table(config, NozzleParameterTable::Filament);
        break;
    default:
        break;
    }
}

// Relationship management copies a process to a single printer. Older copies
// still inherit the legacy process, so adapt both new copies and loaded ones.
// Keep the original preset untouched and take missing nozzle rows from K3.
static void adapt_related_k3_process(const PresetBundle *bundle, DynamicPrintConfig &config, std::string &base_id)
{
    if (!bundle || has_nozzle_type_parameters(config))
        return;
    const auto *machines = config.option<ConfigOptionStrings>("compatible_printers");
    if (!machines || machines->size() != 1)
        return;
    const Preset *printer = bundle->printers.find_preset_baseline(machines->values.front());
    if (!printer || !has_nozzle_type_parameters(printer->config))
        return;
    const auto *model = printer->config.option<ConfigOptionString>("printer_model");
    const auto *profile = printer->config.option<ConfigOptionString>("default_print_profile");
    if (!model || model->value != "Creality K3" || !profile)
        return;

    const auto *types = config.option<ConfigOptionStrings>("print_extruder_variant");
    const auto *ids = config.option<ConfigOptionInts>("print_extruder_id");
    const auto *indices = config.option<ConfigOptionInts>("print_nozzle_variant");
    if (!types || types->size() != 1 || !ids || ids->size() != 1 || ids->values.front() != 1 ||
        !indices || indices->size() != 1 || indices->values.front() != 0)
        return;

    const Preset *parent = bundle->prints.find_preset_baseline(profile->value);
    if (!parent || !parent->is_system)
        return;
    const auto *rows = parent->config.option<ConfigOptionStrings>("print_nozzle_types");
    if (!rows || rows->empty() || types->values.front() != rows->values.front())
        return;

    try {
        DynamicPrintConfig result(config);
        result.set_key_value("print_nozzle_types", types->clone());
        result.erase("print_extruder_variant");
        result.erase("print_extruder_id");
        result.erase("print_nozzle_variant");
        validate_preset_nozzle_parameter_table(result, Preset::TYPE_PRINT);
        result.opt_string("inherits", true) = parent->name;
        const auto table = NozzleParameterTable::Process;
        append_missing_nozzle_type_rows(result, parent->config, table, rows->values);
        validate_nozzle_type_parameter_table(result, table, &printer->config);
        config = std::move(result);
        base_id = parent->setting_id;
    } catch (const ConfigurationError &error) {
        // A malformed copy remains incompatible and cannot block unrelated profiles.
        BOOST_LOG_TRIVIAL(warning) << "Cannot adapt linked K3 process: " << error.what();
    }
}

// Called on a single preset whose owner is known, never on a combined project config.
static void normalize_loaded_preset(DynamicPrintConfig &config, Preset::Type type)
{
    if (type == Preset::TYPE_PRINTER)
        config.erase("wait_for_temperature_after_toolchange");
    validate_preset_nozzle_parameter_table(config, type);
}

// Only a known application default may have its legacy selector defaults removed.
// Explicit source fields and real parent presets are validated without repair.
static void prepare_type_nozzle_preset_defaults(DynamicPrintConfig &defaults,
    const DynamicPrintConfig &source, Preset::Type type)
{
    if (!has_nozzle_type_parameters(source))
        return;
    switch (type) {
    case Preset::TYPE_PRINTER:
        prepare_nozzle_type_parameter_defaults(defaults, NozzleParameterTable::Printer, &source);
        break;
    case Preset::TYPE_PRINT:
        prepare_nozzle_type_parameter_defaults(defaults, NozzleParameterTable::Process, &source);
        break;
    case Preset::TYPE_FILAMENT:
        prepare_nozzle_type_parameter_defaults(defaults, NozzleParameterTable::Filament, &source);
        break;
    default:
        break;
    }
}

static void require_same_nozzle_parameter_schema(const DynamicPrintConfig &project, const DynamicPrintConfig &source)
{
    if (has_nozzle_type_parameters(project) != has_nozzle_type_parameters(source))
        throw ConfigurationError("Invalid nozzle parameter schema: project and source parameter layouts differ");
}

// A Windows filename can retain its original case after another preset has
// overwritten it. The embedded name identifies the actual owner of that file.
static bool equivalent_preset_filename(const std::string& a, const std::string& b)
{
#ifdef _WIN32
    const std::wstring wa = boost::nowide::widen(a);
    const std::wstring wb = boost::nowide::widen(b);
    return CompareStringOrdinal(wa.c_str(), -1, wb.c_str(), -1, TRUE) == CSTR_EQUAL;
#else
    return a == b;
#endif
}

static std::optional<std::string> preset_file_owner(const fs::path& path)
{
    try {
        boost::nowide::ifstream stream(path.string());
        const json data = json::parse(stream, nullptr, false);
        if (data.is_object() && data.contains(BBL_JSON_KEY_NAME) && data[BBL_JSON_KEY_NAME].is_string())
            return data[BBL_JSON_KEY_NAME].get<std::string>();
    } catch (const std::exception&) {
        // Unreadable files are occupied, not safe targets for another preset.
    }
    return std::nullopt;
}

//BBS: add a function to load the version from xxx.json
Semver get_version_from_json(std::string file_path)
{
    try {
        boost::nowide::ifstream ifs(file_path);
        json j;
        ifs >> j;

        // A syntactically valid JSON value is not necessarily a valid vendor
        // manifest. In particular, calling at() on a file containing `null`
        // throws type_error and prevents PresetUpdater from replacing the
        // damaged manifest with the bundled resource copy.
        if (!j.is_object() || !j.contains(BBL_JSON_KEY_VERSION) ||
            !j[BBL_JSON_KEY_VERSION].is_string()) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": invalid profile manifest " << file_path
                                     << ", expected an object with a string \"" << BBL_JSON_KEY_VERSION << "\"";
            return Semver();
        }

        std::string version_str = j[BBL_JSON_KEY_VERSION].get<std::string>();

        auto config_version = Semver::parse(version_str);
        if (! config_version) {
            return Semver();
        } else {
            return *config_version;
        }
    }
    catch (const nlohmann::json::exception &err) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": parse " << file_path
                                 << " got a JSON exception, reason = " << err.what();
        return Semver();
    }
}

//BBS: look up the "showVersion" of a printer model / nozzle combination in a single profile_version.json
static std::string get_show_version_from_profile_version_json(const boost::filesystem::path &file_path,
                                                             const std::string             &printer_model,
                                                             double                         nozzle_diameter)
{
    try {
        if (!boost::filesystem::is_regular_file(file_path))
            return std::string();

        boost::nowide::ifstream ifs(file_path.string());
        json                    j;
        ifs >> j;

        // The file is keyed by vendor name ("Creality"), each value being an array of
        // { "name", "showVersion", "nozzleDiameter": [...] } entries.
        for (auto vendor_it = j.begin(); vendor_it != j.end(); ++vendor_it) {
            if (!vendor_it.value().is_array())
                continue;
            for (const auto &entry : vendor_it.value()) {
                if (!entry.is_object())
                    continue;
                auto name_it = entry.find("name");
                if (name_it == entry.end() || !name_it->is_string() || name_it->get<std::string>() != printer_model)
                    continue;
                auto version_it = entry.find("showVersion");
                if (version_it == entry.end() || !version_it->is_string())
                    continue;
                auto nozzle_it = entry.find("nozzleDiameter");
                if (nozzle_it == entry.end() || !nozzle_it->is_array())
                    continue;
                // Multi extruder entries repeat the same diameter, matching any of them is enough.
                for (const auto &nozzle : *nozzle_it) {
                    if (!nozzle.is_string())
                        continue;
                    try {
                        if (std::abs(std::stod(nozzle.get<std::string>()) - nozzle_diameter) < 1e-6)
                            return version_it->get<std::string>();
                    } catch (const std::exception &) {
                        // Not a number, ignore this nozzle entry.
                    }
                }
            }
        }
    } catch (const std::exception &err) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": failed to read " << file_path.string() << ": " << err.what();
    }

    return std::string();
}

//BBS: parameter package version of a printer model / nozzle diameter combination
std::string get_printer_profile_show_version(const std::string &vendor_name, const std::string &printer_model, double nozzle_diameter)
{
    if (vendor_name.empty() || printer_model.empty())
        return std::string();

    // Only the runtime copy is consulted, it is kept up to date whenever a parameter package is
    // installed. Vendors without a parameter package have no profile_version.json at all.
    const boost::filesystem::path version_file = boost::filesystem::path(data_dir()) / PRESET_SYSTEM_DIR / vendor_name /
                                                 "profile_version.json";
    boost::system::error_code     ec;
    if (!boost::filesystem::is_regular_file(version_file, ec))
        return std::string();

    // Parsing the file on every slicing request would be wasteful, the result is cached per
    // file / printer model / nozzle. Installing a parameter package rewrites the file, so its
    // write time and size are part of the key to let the cache invalidate itself.
    const std::time_t    write_time = boost::filesystem::last_write_time(version_file, ec);
    const std::uintmax_t file_size  = ec ? 0 : boost::filesystem::file_size(version_file, ec);
    const std::string    cache_key  = version_file.string() + '|' + std::to_string(ec ? 0 : write_time) + '|' +
                                  std::to_string(file_size) + '|' + printer_model + '|' + std::to_string(nozzle_diameter);

    static std::mutex                                   cache_mutex;
    static std::unordered_map<std::string, std::string> cache;
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        auto                        it = cache.find(cache_key);
        if (it != cache.end())
            return it->second;
    }

    std::string version = get_show_version_from_profile_version_json(version_file, printer_model, nozzle_diameter);
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        cache[cache_key] = version;
    }
    return version;
}

//BBS: add a function to load the key-values from xxx.json
int get_values_from_json(std::string file_path, std::vector<std::string>& keys, std::map<std::string, std::string>& key_values)
{
    try {
        boost::nowide::ifstream ifs(file_path);
        json j;
        ifs >> j;

        for (int i=0; i < keys.size(); i++)
        {
            if (j.contains(keys[i])) {
                std::string value = j.at(keys[i]);
                key_values.emplace(keys[i], value);
            }
        }
    }
    catch(nlohmann::detail::parse_error &err) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": parse "<<file_path<<" got a nlohmann::detail::parse_error, reason = " << err.what();
        //throw ConfigurationError(format("Failed loading json file \"%1%\": %2%", file_path, err.what()));
        return 0;
    }
    return key_values.size();
}

ConfigFileType guess_config_file_type(const ptree &tree)
{
    size_t app_config   = 0;
    size_t bundle       = 0;
    size_t config       = 0;
    for (const ptree::value_type &v : tree) {
        if (v.second.empty()) {
            if (
#ifdef SUPPORT_BACKGROUND_PROCESSING
                v.first == "background_processing" ||
#endif
                v.first == "last_export_path")
                ++ app_config;
            else if (v.first == "nozzle_diameter" ||
                v.first == "filament_diameter")
                ++ config;
        } else if (boost::algorithm::starts_with(v.first, "print:") ||
            boost::algorithm::starts_with(v.first, "filament:") ||
            boost::algorithm::starts_with(v.first, "printer:") ||
            v.first == "settings")
            ++ bundle;
        else if (v.first == "presets") {
            ++ app_config;
            ++ bundle;
        } else if (v.first == "recent") {
            for (auto &kvp : v.second)
                if (kvp.first == "settings_folder" || kvp.first == "last_opened_folder")
                    ++ app_config;
        }
    }
    return (app_config > bundle && app_config > config) ? CONFIG_FILE_TYPE_APP_CONFIG :
           (bundle > config) ? CONFIG_FILE_TYPE_CONFIG_BUNDLE : CONFIG_FILE_TYPE_CONFIG;
}


VendorProfile VendorProfile::from_ini(const boost::filesystem::path &path, bool load_all)
{
    ptree tree;
    boost::filesystem::ifstream ifs(path);
    boost::property_tree::read_ini(ifs, tree);
    return VendorProfile::from_ini(tree, path, load_all);
}

static const std::unordered_map<std::string, std::string> pre_family_model_map {{
    { "MK3",        "MK3" },
    { "MK3MMU2",    "MK3" },
    { "MK2.5",      "MK2.5" },
    { "MK2.5MMU2",  "MK2.5" },
    { "MK2S",       "MK2" },
    { "MK2SMM",     "MK2" },
    { "SL1",        "SL1" },
}};

VendorProfile VendorProfile::from_ini(const ptree &tree, const boost::filesystem::path &path, bool load_all)
{
    static const std::string printer_model_key = "printer_model:";
    static const std::string filaments_section = "default_filaments";
    static const std::string materials_section = "default_sla_materials";

    const std::string id = path.stem().string();

    if (! boost::filesystem::exists(path)) {
        throw Slic3r::RuntimeError((boost::format("Cannot load Vendor Config Bundle `%1%`: File not found: `%2%`.") % id % path).str());
    }

    VendorProfile res(id);

    // Helper to get compulsory fields
    auto get_or_throw = [&](const ptree &tree, const std::string &key) -> ptree::const_assoc_iterator
    {
        auto res = tree.find(key);
        if (res == tree.not_found()) {
            throw Slic3r::RuntimeError((boost::format("Vendor Config Bundle `%1%` is not valid: Missing secion or key: `%2%`.") % id % key).str());
        }
        return res;
    };

    // Load the header
    const auto &vendor_section = get_or_throw(tree, "vendor")->second;
    res.name = get_or_throw(vendor_section, "name")->second.data();

    auto config_version_str = get_or_throw(vendor_section, "config_version")->second.data();
    auto config_version = Semver::parse(config_version_str);
    if (! config_version) {
        throw Slic3r::RuntimeError((boost::format("Vendor Config Bundle `%1%` is not valid: Cannot parse config_version: `%2%`.") % id % config_version_str).str());
    } else {
        res.config_version = std::move(*config_version);
    }

    // Load URLs
    const auto config_update_url = vendor_section.find("config_update_url");
    if (config_update_url != vendor_section.not_found()) {
        res.config_update_url = config_update_url->second.data();
    }

    const auto changelog_url = vendor_section.find("changelog_url");
    if (changelog_url != vendor_section.not_found()) {
        res.changelog_url = changelog_url->second.data();
    }

    if (! load_all) {
        return res;
    }

    // Load printer models
    for (auto &section : tree) {
        if (boost::starts_with(section.first, printer_model_key)) {
            VendorProfile::PrinterModel model;
            model.id = section.first.substr(printer_model_key.size());
            model.name = section.second.get<std::string>("name", model.id);

            const char *technology_fallback = boost::algorithm::starts_with(model.id, "SL") ? "SLA" : "FFF";

            auto technology_field = section.second.get<std::string>("technology", technology_fallback);
            if (! ConfigOptionEnum<PrinterTechnology>::from_string(technology_field, model.technology)) {
                BOOST_LOG_TRIVIAL(error) << boost::format("Vendor bundle: `%1%`: Invalid printer technology field: `%2%`") % id % technology_field;
                model.technology = ptFFF;
            }

            model.family = section.second.get<std::string>("family", std::string());
            if (model.family.empty() && res.name == "BBL") {
                // If no family is specified, it can be inferred for known printers
                const auto from_pre_map = pre_family_model_map.find(model.id);
                if (from_pre_map != pre_family_model_map.end()) { model.family = from_pre_map->second; }
            }
#if 0
            // Remove SLA printers from the initial alpha.
            if (model.technology == ptSLA)
                continue;
#endif
            section.second.get<std::string>("variants", "");
            const auto variants_field = section.second.get<std::string>("variants", "");
            std::vector<std::string> variants;
            if (Slic3r::unescape_strings_cstyle(variants_field, variants)) {
                for (const std::string &variant_name : variants) {
                    if (model.variant(variant_name) == nullptr)
                        model.variants.emplace_back(VendorProfile::PrinterVariant(variant_name));
                }
            } else {
                BOOST_LOG_TRIVIAL(error) << boost::format("Vendor bundle: `%1%`: Malformed variants field: `%2%`") % id % variants_field;
            }
            auto default_materials_field = section.second.get<std::string>("default_materials", "");
            if (default_materials_field.empty())
            	default_materials_field = section.second.get<std::string>("default_filaments", "");
            if (Slic3r::unescape_strings_cstyle(default_materials_field, model.default_materials)) {
            	Slic3r::sort_remove_duplicates(model.default_materials);
            	if (! model.default_materials.empty() && model.default_materials.front().empty())
            		// An empty material was inserted into the list of default materials. Remove it.
            		model.default_materials.erase(model.default_materials.begin());
            } else {
                BOOST_LOG_TRIVIAL(error) << boost::format("Vendor bundle: `%1%`: Malformed default_materials field: `%2%`") % id % default_materials_field;
            }
            model.bed_model   = section.second.get<std::string>("bed_model", "");
            model.bed_texture = section.second.get<std::string>("bed_texture", "");
            model.default_bed_type = section.second.get<std::string>("default_bed_type", "");
            if (! model.id.empty() && ! model.variants.empty())
                res.models.push_back(std::move(model));
        }
    }

    // Load filaments and sla materials to be installed by default
    const auto filaments = tree.find(filaments_section);
    if (filaments != tree.not_found()) {
        for (auto &pair : filaments->second) {
            if (pair.second.data() == "1") {
                res.default_filaments.insert(pair.first);
            }
        }
    }
    const auto materials = tree.find(materials_section);
    if (materials != tree.not_found()) {
        for (auto &pair : materials->second) {
            if (pair.second.data() == "1") {
                res.default_sla_materials.insert(pair.first);
            }
        }
    }

    return res;
}

std::vector<std::string> VendorProfile::families() const
{
    std::vector<std::string> res;
    unsigned num_familiies = 0;

    for (auto &model : models) {
        if (std::find(res.begin(), res.end(), model.family) == res.end()) {
            res.push_back(model.family);
            num_familiies++;
        }
    }

    return res;
}

// Suffix to be added to a modified preset name in the combo box.
static std::string g_suffix_modified = " (modified)";
const std::string& Preset::suffix_modified()
{
    return g_suffix_modified;
}

void Preset::update_suffix_modified(const std::string& new_suffix_modified)
{
    g_suffix_modified = new_suffix_modified;
}
// Remove an optional "(modified)" suffix from a name.
// This converts a UI name to a unique preset identifier.
std::string Preset::remove_suffix_modified(const std::string &name)
{
    return boost::algorithm::starts_with(name, g_suffix_modified) ?
        name.substr(g_suffix_modified.size()) :
        name;
}

// Update new extruder fields at the printer profile.
void Preset::normalize(DynamicPrintConfig& config)
{
    if (has_nozzle_type_parameters(config)) {
        // Type rows and public values are authored data, not physical nozzle slots.
        // Keep them intact while the new editing/runtime paths are introduced.
        if (const auto* types = config.option<ConfigOptionStrings>("printer_nozzle_types"); types != nullptr && !types->empty())
            validate_preset_nozzle_parameter_table(config, Preset::TYPE_PRINTER);
        if (const auto* types = config.option<ConfigOptionStrings>("print_nozzle_types"); types != nullptr && !types->empty())
            validate_preset_nozzle_parameter_table(config, Preset::TYPE_PRINT);
        if (const auto* types = config.option<ConfigOptionStrings>("filament_nozzle_types"); types != nullptr && !types->empty())
            validate_preset_nozzle_parameter_table(config, Preset::TYPE_FILAMENT);
        handle_legacy_sla(config);
        return;
    }
    const auto *filament_diameter = dynamic_cast<const ConfigOptionVector<double> *>(config.option("filament_diameter"));
    const auto *nozzle_diameter = dynamic_cast<const ConfigOptionVector<double> *>(config.option("nozzle_diameter"));
    // A combined project config may contain more filament slots than physical nozzles.
    // Normalize each family using its own count so multi-material presets are not truncated.
    const size_t num_filaments = filament_diameter != nullptr ? filament_diameter->size() : 1;
    if (nozzle_diameter != nullptr)
        config.set_num_extruders((unsigned int)nozzle_diameter->size());

    if (config.option("filament_diameter") != nullptr) {
        // This config contains single or multiple filament presets.
        // Ensure that the filament preset vector options contain the correct number of values.
        const auto& defaults = FullPrintConfig::defaults();
        for (const std::string& key : Preset::filament_options()) {
            if (key == "compatible_prints" || key == "compatible_printers" || key == "filament_nozzle_types")
                continue;
            if (filament_options_with_variant.count(key) != 0)
                continue;
            // Import validates these against real filament slots, not parameter rows.
            if (std::find(filament_constraint_keys().begin(), filament_constraint_keys().end(), key) != filament_constraint_keys().end())
                continue;
            auto* opt = config.option(key, false);
            /*assert(opt != nullptr);
            assert(opt->is_vector());*/
            if (opt != nullptr && opt->is_vector())
                static_cast<ConfigOptionVectorBase*>(opt)->resize(num_filaments, defaults.option(key));
        }
        // The following keys are mandatory for the UI, but they are not part of FullPrintConfig, therefore they are handled separately.
        for (const std::string key : {"filament_settings_id"}) {
            auto* opt = config.option(key, false);
            assert(opt == nullptr || opt->type() == coStrings);
            if (opt != nullptr && opt->type() == coStrings)
                static_cast<ConfigOptionStrings*>(opt)->values.resize(num_filaments, std::string());
        }
    }

    handle_legacy_sla(config);
}

std::string Preset::remove_invalid_keys(DynamicPrintConfig &config, const DynamicPrintConfig &default_config)
{
    std::string incorrect_keys;
    for (const std::string &key : config.keys())
        if (! default_config.has(key)) {
            if (incorrect_keys.empty())
                incorrect_keys = key;
            else {
                incorrect_keys += ", ";
                incorrect_keys += key;
            }
            config.erase(key);
        }
    return incorrect_keys;
}

std::string  Preset::get_type_string(Preset::Type type)
{
    switch (type) {
        case Preset::Type::TYPE_FILAMENT:
            return PRESET_FILAMENT_NAME;
        case Preset::Type::TYPE_PRINT:
            return PRESET_PRINT_NAME;
        case Preset::Type::TYPE_PRINTER:
            return PRESET_PRINTER_NAME;
        case Preset::Type::TYPE_PHYSICAL_PRINTER:
            return "physical_printer";
        case Preset::Type::TYPE_INVALID:
            return "invalid";
        default:
            return "invalid";
    }
}

std::string  Preset::get_iot_type_string(Preset::Type type)
{
    switch (type) {
    case Preset::Type::TYPE_FILAMENT:
        return PRESET_IOT_FILAMENT_TYPE;
    case Preset::Type::TYPE_PRINT:
        return PRESET_IOT_PRINT_TYPE;
    case Preset::Type::TYPE_PRINTER:
        return PRESET_IOT_PRINTER_TYPE;

    default:
        return "invalid";
    }
}

std::string Preset::get_cloud_type_string(Preset::Type type)
{
    switch (type) {
    case Preset::Type::TYPE_FILAMENT: return "materia";
    case Preset::Type::TYPE_PRINT: return "process";
    case Preset::Type::TYPE_PRINTER: return "printer";

    default: return "invalid";
    }
}

//make the type string compatibility with local and iot type string
Preset::Type Preset::get_type_from_string(std::string type_str)
{
    if (type_str.compare(PRESET_PRINT_NAME) == 0 || type_str.compare(PRESET_IOT_PRINT_TYPE) == 0)
        return Preset::Type::TYPE_PRINT;
    else if (type_str.compare(PRESET_FILAMENT_NAME) == 0 || type_str.compare(PRESET_IOT_FILAMENT_TYPE) == 0)
        return Preset::Type::TYPE_FILAMENT;
    else if (type_str.compare(PRESET_PRINTER_NAME) == 0 || type_str.compare(PRESET_IOT_PRINTER_TYPE) == 0)
        return Preset::Type::TYPE_PRINTER;
    else
        return Preset::Type::TYPE_INVALID;
}

std::vector<std::string> Preset::compatibles() const
{
    std::vector<std::string> cp;
    if (type == TYPE_PRINT || type == TYPE_FILAMENT) {
        const ConfigOptionVectorBase* vec = static_cast<const ConfigOptionVectorBase*>(config.option("compatible_printers"));
        cp                                = vec->vserialize();
    } else if (type == TYPE_PRINTER) {
        const ConfigOptionVectorBase* vec = static_cast<const ConfigOptionVectorBase*>(config.option("default_filament_profile"));
        cp                                = vec->vserialize();
    }
    return cp;
}

void Preset::load_info(const std::string& file)
{
    try {
        boost::property_tree::ptree tree;
        boost::nowide::ifstream ifs(file);
        boost::property_tree::read_ini(ifs, tree);
        if (tree.empty()) return;
        for (const boost::property_tree::ptree::value_type &v : tree) {
            if (v.first.compare("sync_info") == 0)
                this->sync_info = v.second.get_value<std::string>();
            else if (v.first.compare("user_id") == 0)
                this->user_id = v.second.get_value<std::string>();
            else if (v.first.compare("setting_id") == 0) {
                this->setting_id = v.second.get_value<std::string>();
                if (this->setting_id.compare("null") == 0)
                    this->setting_id.clear();
            }
            else if (v.first.compare("base_id") == 0) {
                this->base_id = v.second.get_value<std::string>();
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " load info from: " << file << " and base_id: " << this->base_id;
                if (this->base_id.compare("null") == 0)
                    this->base_id.clear();
            }
            else if (v.first.compare("updated_time") == 0) {
                std::string time = v.second.get_value<std::string>();
                this->updated_time = std::atoll(time.c_str());
            }
        }
    }
    catch (...) {
        return;
    }

    //TODO: workaround for current info file convert, will remove it later
    if (this->updated_time == 0) {
        this->updated_time = (long long)Slic3r::Utils::get_current_time_utc();
        //this->sync_info = "update";
        BOOST_LOG_TRIVIAL(info) << boost::format("old info file, updated time to %1%") % this->updated_time;
        save_info();
    }
}

void Preset::save_info(std::string file)
{
    //BBS: add project embedded preset logic
    if (this->is_project_embedded)
        return;
    if (file.empty()) {
        fs::path idx_file(this->file);
        idx_file.replace_extension(".info");
        file = idx_file.string();
    }

    boost::nowide::ofstream c;
    c.open(file, std::ios::out | std::ios::trunc);
    std::string sync_info_to_save;
    //BBS: hold is used for stop requesting to server this time
    if (this->sync_info.compare("hold") != 0)
        sync_info_to_save = this->sync_info;
    c << "sync_info" << " = " << sync_info_to_save << std::endl;
    c << "user_id" << " = " << this->user_id << std::endl;
    c << "setting_id" << " = " << this->setting_id << std::endl;
    c << "base_id" << " = " << this->base_id << std::endl;
    c << "updated_time" << " = " << std::to_string(this->updated_time) << std::endl;
    c.close();
}

void Preset::remove_files()
{
    //BBS: add project embedded preset logic
    if (this->is_project_embedded)
        return;
    // Erase the preset file.
    boost::nowide::remove(this->file.c_str());
    fs::path idx_path(this->file);
    idx_path.replace_extension(".info");
    if (fs::exists(idx_path))
        boost::nowide::remove(idx_path.string().c_str());
}

//BBS: add logic for only difference save
void Preset::save(DynamicPrintConfig* parent_config)
{
    //BBS: add project embedded preset logic
    if (this->is_project_embedded)
        return;
    //BBS: change to json format
    //this->config.save(this->file);
    std::string from_str;
    if (this->is_user())
        from_str = std::string("User");
    else if (this->is_project_embedded)
        from_str = std::string("Project");
    else if (this->is_system)
        from_str = std::string("System");
    else
        from_str = std::string("Default");

    boost::filesystem::create_directories(fs::path(this->file).parent_path());

    //BBS: only save difference if it has parent
    if (parent_config) {
        DynamicPrintConfig temp_config;
        std::vector<std::string> dirty_options = config.diff(*parent_config);

        for (auto option: dirty_options)
        {
            ConfigOption *opt_src = config.option(option);
            ConfigOption *opt_dst = temp_config.option(option, true);
            opt_dst->set(opt_src);
        }
        temp_config.save_to_json(this->file, this->name, from_str, this->version.to_string(), this->custom_defined, this->base_id);
    } else if (!filament_id.empty() && inherits().empty()) {
        DynamicPrintConfig temp_config = config;
        temp_config.set_key_value(BBL_JSON_KEY_FILAMENT_ID, new ConfigOptionString(filament_id));
        temp_config.save_to_json(this->file, this->name, from_str, this->version.to_string(), this->custom_defined, this->base_id);
    } else {
        this->config.save_to_json(this->file, this->name, from_str, this->version.to_string(), this->custom_defined, this->base_id);
    }
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " save config for: " << this->name << " and filament_id: " << filament_id << " and base_id: " << this->base_id;

    fs::path idx_file(this->file);
    idx_file.replace_extension(".info");
    this->save_info(idx_file.string());
}

void Preset::reload(Preset const &parent)
{
    DynamicPrintConfig config;
    // BBS: change to json format
    // ConfigSubstitutions config_substitutions = config.load_from_ini(preset.file, substitution_rule);
    std::map<std::string, std::string> key_values;
    std::string                        reason;
    ForwardCompatibilitySubstitutionRule substitution_rule    = ForwardCompatibilitySubstitutionRule::Disable;
    try {
        ConfigSubstitutions                config_substitutions = config.load_from_json(file, substitution_rule, key_values, reason);
        if (!reason.empty())
            throw ConfigurationError(reason);
        if (type == Preset::TYPE_FILAMENT)
            validate_filament_constraint_cardinality(config, 1);
        validate_nozzle_parameter_inheritance(parent.config, config);
        DynamicPrintConfig loaded_config(parent.config);
        loaded_config.apply(std::move(config));
        normalize_loaded_preset(loaded_config, type);
        this->config = std::move(loaded_config);
    } catch (const std::exception &err) {
        BOOST_LOG_TRIVIAL(error) << boost::format("Failed loading the user-config file: %1%. Reason: %2%") % file % err.what();
    }
}

// Return a label of this preset, consisting of a name and a "(modified)" suffix, if this preset is dirty.
std::string Preset::label(bool no_alias) const
{
    return (this->is_dirty ? g_suffix_modified : "")
        + ((no_alias || this->alias.empty()) ? this->name : this->alias);
}

namespace {

PresetCompatibilityResult evaluate_preset_compatibility_rule(const DynamicPrintConfig &source, const Preset &target,
    const char *list_key, const char *condition_key, bool source_is_default,
    const std::vector<std::string> &additional_names, bool allow_parent, const DynamicPrintConfig *extra_config)
{
    const ConfigOption *list_option = source.option(list_key);
    const auto *names = dynamic_cast<const ConfigOptionStrings *>(list_option);
    if (list_option != nullptr && names == nullptr)
        return {PresetCompatibilityStatus::InvalidConfiguration, std::string(list_key) + ": expected a list of preset names"};

    if (names != nullptr && !names->empty()) {
        const auto matches = [&](const std::string &name) {
            return std::find(names->values.begin(), names->values.end(), name) != names->values.end();
        };
        if (source_is_default || target.name.empty() || matches(target.name) ||
            std::any_of(additional_names.begin(), additional_names.end(), matches))
            return {};
        if (allow_parent && !target.is_system) {
            const ConfigOption *parent_option = target.config.option("inherits");
            const auto *parent = dynamic_cast<const ConfigOptionString *>(parent_option);
            if (parent_option != nullptr && parent == nullptr)
                return {PresetCompatibilityStatus::InvalidConfiguration, "inherits: expected a parent preset name"};
            if (parent != nullptr && matches(parent->value))
                return {};
        }
        return {PresetCompatibilityStatus::Incompatible, {}};
    }
    const ConfigOption *condition_option = source.option(condition_key);
    const auto *condition = dynamic_cast<const ConfigOptionString *>(condition_option);
    if (condition_option != nullptr && condition == nullptr)
        return {PresetCompatibilityStatus::InvalidConfiguration, std::string(condition_key) + ": expected an expression string"};
    if (condition != nullptr && !condition->value.empty()) {
        try {
            return {PlaceholderParser::evaluate_boolean_expression(condition->value, target.config, extra_config)
                ? PresetCompatibilityStatus::Compatible : PresetCompatibilityStatus::Incompatible, {}};
        } catch (const std::runtime_error &error) {
            return {PresetCompatibilityStatus::InvalidConfiguration,
                std::string(condition_key) + " for " + target.name + ": " + error.what()};
        }
    }
    return {};
}

bool legacy_compatibility_value(const PresetCompatibilityResult &result, const Preset &source)
{
    if (result.status != PresetCompatibilityStatus::InvalidConfiguration)
        return result.is_compatible();
    BOOST_LOG_TRIVIAL(warning) << "Invalid preset compatibility for " << source.name << ": " << result.diagnostic;
    // Ordinary presets retain their historical fail-open behavior.
    return !has_nozzle_type_parameters(source.config);
}

} // namespace

PresetCompatibilityResult evaluate_compatibility_with_printer(const DynamicPrintConfig &source, const Preset &printer,
    bool source_is_default, const std::vector<std::string> &additional_printer_names, const DynamicPrintConfig *extra_config)
{
    DynamicPrintConfig context;
    if (extra_config == nullptr) {
        // Only materialize expression context when a condition expression can actually be evaluated.
        const auto *names = dynamic_cast<const ConfigOptionStrings *>(source.option("compatible_printers"));
        const auto *condition = dynamic_cast<const ConfigOptionString *>(source.option("compatible_printers_condition"));
        if ((names == nullptr || names->empty()) && condition != nullptr && !condition->value.empty()) {
            context.set_key_value("printer_preset", new ConfigOptionString(printer.name));
            const auto *diameters = dynamic_cast<const ConfigOptionFloats *>(printer.config.option("nozzle_diameter"));
            context.set_key_value("num_extruders", new ConfigOptionInt(
                diameters != nullptr && !diameters->empty() ? int(diameters->size()) : 1));
            extra_config = &context;
        }
    }
    return evaluate_preset_compatibility_rule(source, printer, "compatible_printers", "compatible_printers_condition",
        source_is_default, additional_printer_names, true, extra_config);
}

PresetCompatibilityResult evaluate_compatibility_with_print(const DynamicPrintConfig &source, const Preset &print,
    bool source_is_default)
{
    return evaluate_preset_compatibility_rule(source, print, "compatible_prints", "compatible_prints_condition",
        source_is_default, {}, false, nullptr);
}

bool is_compatible_with_print(const PresetWithVendorProfile &preset, const PresetWithVendorProfile &active_print,
    const PresetWithVendorProfile & /* active_printer */)
{
    return legacy_compatibility_value(evaluate_compatibility_with_print(
        preset.preset.config, active_print.preset, preset.preset.is_default), preset.preset);
}

bool is_compatible_with_printer(const PresetWithVendorProfile &preset, const PresetWithVendorProfile &active_printer,
    const DynamicPrintConfig *extra_config)
{
    return legacy_compatibility_value(evaluate_compatibility_with_printer(
        preset.preset.config, active_printer.preset, preset.preset.is_default, {}, extra_config), preset.preset);
}

bool is_compatible_with_printer(const PresetWithVendorProfile &preset, const PresetWithVendorProfile &active_printer)
{
    return is_compatible_with_printer(preset, active_printer, nullptr);
}

void Preset::set_visible_from_appconfig(const AppConfig &app_config)
{
    //BBS: add config related log
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": name %1%, is_visible %2%")%name % is_visible;
    if (vendor == nullptr) { return; }

    if (type == TYPE_PRINTER) {
        const std::string &model = config.opt_string("printer_model");
        const std::string &variant = config.opt_string("printer_variant");
        if (model.empty() || variant.empty())
        	return;
        is_visible = app_config.get_variant(vendor->id, model, variant);
    } else if (type == TYPE_FILAMENT || type == TYPE_SLA_MATERIAL) {
    	const std::string &section_name = (type == TYPE_FILAMENT) ? AppConfig::SECTION_FILAMENTS : AppConfig::SECTION_MATERIALS;
    	if (app_config.has_section(section_name)) {
            // Check whether this profile is marked as "installed" in PrusaSlicer.ini,
    		// or whether a profile is marked as "installed", which this profile may have been renamed from.
	    	const std::map<std::string, std::string> &installed = app_config.get_section(section_name);
	    	auto has = [&installed](const std::string &name) {
	    		auto it = installed.find(name);
				return it != installed.end() && ! it->second.empty();
	    	};
	    	is_visible = has(this->name);
	    	for (auto it = this->renamed_from.begin(); ! is_visible && it != this->renamed_from.end(); ++ it)
	    		is_visible = has(*it);
	    }
    }
    //BBS: add config related log
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": name %1%, is_visible set to %2%")%name % is_visible;
}

void Preset::set_user_presets_from_appconfig(const AppConfig& app_config)
{
    //if (vendor == nullptr) { return; }
    if (type == TYPE_PRINTER) 
    {
        //const std::string &model = config.opt_string("printer_model");
        //if (model.empty())
        //	return;
         //m_is_user_printer_hidden = app_config.get_userPresets(model);
        if(this->name.empty()) return ;
         m_is_user_printer_hidden = app_config.get_userPresets(this->name);

    } 
}

std::string Preset::get_filament_type(std::string &display_filament_type)
{
    return config.get_filament_type(display_filament_type);
}

std::string Preset::get_printer_type(PresetBundle *preset_bundle)
{
    if (preset_bundle) {
        auto config = &preset_bundle->printers.get_edited_preset().config;
        std::string vendor_name;
        for (auto vendor_profile : preset_bundle->vendors) {
            for (auto vendor_model : vendor_profile.second.models)
                if (vendor_model.name == config->opt_string("printer_model"))
                {
                    vendor_name = vendor_profile.first;
                    return vendor_model.model_id;
                }
        }
    }
    return "";
}

std::string Preset::get_current_printer_type(PresetBundle *preset_bundle)
{
    if (preset_bundle) {
        auto config = &(this->config);
        std::string vendor_name;
        for (auto vendor_profile : preset_bundle->vendors) {
            for (auto vendor_model : vendor_profile.second.models)
                if (vendor_model.name == config->opt_string("printer_model")) {
                    vendor_name = vendor_profile.first;
                    return vendor_model.model_id;
                }
        }
    }
    return "";
}

bool Preset::has_lidar(PresetBundle *preset_bundle)
{
    bool has_lidar = false;
    if (preset_bundle) {
        auto config = &preset_bundle->printers.get_edited_preset().config;
        std::string vendor_name;
        for (auto vendor_profile : preset_bundle->vendors) {
            for (auto vendor_model : vendor_profile.second.models)
                if (vendor_model.name == config->opt_string("printer_model")) {
                    vendor_name = vendor_profile.first;
                    break;
                }
        }
        if (!vendor_name.empty())
            has_lidar = vendor_name.compare("BBL") == 0 ? true : false;
    }
    return has_lidar;
}

bool Preset::is_custom_defined()
{
    if (custom_defined == "1")
        return true;
    return false;
}

BedType Preset::get_default_bed_type(PresetBundle* preset_bundle)
{
    VendorProfile::PrinterModel current_vendor_model;
    for (auto vendor_profile : preset_bundle->vendors) {
            for (auto vendor_model : vendor_profile.second.models)
                if (vendor_model.name == this->config.opt_string("printer_model"))
                {
                    //vendor_name = vendor_profile.first;
                    current_vendor_model = vendor_model;
                    //return vendor_model.model_id;
                }
        }

    std::string model_id = current_vendor_model.id;
    if (model_id == "BL-P001" || model_id == "BL-P002" || model_id == "C13") {
        return BedType::btPC;
    } else if (model_id == "C11") {
        return BedType::btPEI;
    }
    const ConfigOptionDef* bed_type_def       = print_config_def.get("curr_bed_type");
     for (const auto& key_val : *bed_type_def->enum_keys_map) {
        if(key_val.first == current_vendor_model.default_bed_type)
        {
            return (BedType)key_val.second;
        }
        
    }
    return BedType::btPEI;
}

bool Preset::has_cali_lines(PresetBundle* preset_bundle)
{
    std::string model_id = this->get_printer_type(preset_bundle);
    if (model_id == "BL-P001" || model_id == "BL-P002" || model_id == "C13") {
        return true;
    }
    return false;
}

static std::vector<std::string> s_Preset_print_options {
    "layer_height", "initial_layer_print_height", "enable_mixed_color_sublayer", "mixed_color_min_sublayer_height", "zaa_enabled", "zaa_wall_lowering_min_slope", "zaa_slice_plane_offset", "zaa_lock_top_surface_fill_direction", "wall_loops", "alternate_extra_wall", "slice_closing_radius", "ignore_inner_color","spiral_mode", "spiral_mode_smooth", "spiral_mode_max_xy_smoothing", "slicing_mode",
    "top_shell_layers", "top_shell_thickness", "top_color_penetration_layers",
    "bottom_shell_layers", "bottom_shell_thickness", "bottom_color_penetration_layers",
    "extra_perimeters_on_overhangs", "ensure_vertical_shell_thickness", "reduce_crossing_wall", "detect_thin_wall", "detect_overhang_wall", "overhang_reverse", "overhang_reverse_threshold","overhang_reverse_internal_only", "wall_direction","smooth_speed_discontinuity_area","smooth_coefficient",
    "seam_position",
    "staggered_inner_seams",
    "material_flow_dependent_temperature",
    "material_flow_temp_graph",
    "wall_sequence",
    "is_infill_first",
    "sparse_infill_density",
    "tpms_start_infill_density",
    "tpms_end_infill_density",
    "tpms_gradual_direction",
    "interior_coefficient",
    "surface_coefficient",
    "cell_type",
    "ai_infill",
    "skin_infill_line_width",
    "skeleton_infill_line_width",
    "skeleton_wipe_line_width",
    "fill_multiline",
    "infill_overhang_angle",
    "infill_shift_step",
    "infill_rotate_step",
    "lateral_lattice_angle_1",
    "lateral_lattice_angle_2",
    "symmetric_infill_y_axis",
    "skeleton_infill_density",
    "minimum_skeleton_infill_density",
    "infill_lock_depth",
    "skin_infill_depth",
    "skin_infill_density",
    "align_infill_direction_to_model",
    "sparse_infill_pattern",
    "locked_skin_infill_pattern",
    "locked_skeleton_infill_pattern",
    "top_surface_pattern",
    "bottom_surface_pattern",
    "infill_direction", "solid_infill_direction", "rotate_solid_infill_direction",  "counterbore_hole_bridging",
    "minimum_sparse_infill_area", "reduce_infill_retraction","internal_solid_infill_pattern","gap_fill_target",
    "ironing_type", "ironing_pattern", "ironing_flow", "ironing_speed", "ironing_spacing", "ironing_angle",
    "support_ironing","support_ironing_pattern","support_ironing_flow","support_ironing_spacing",
    "max_travel_detour_distance","overhang_optimization",
    "fuzzy_skin", "fuzzy_skin_mode", "fuzzy_skin_noise_type",
    "fuzzy_skin_thickness", "fuzzy_skin_point_distance",
    "fuzzy_skin_scale", "fuzzy_skin_octaves", "fuzzy_skin_persistence",
    "fuzzy_skin_first_layer",
    "max_volumetric_extrusion_rate_slope", "max_volumetric_extrusion_rate_slope_segment_length",
    "extrusion_rate_smoothing_external_perimeter_only",
    "enable_island_detection", "island_acceleration_multiplier",
    "msao_recovery_enable", "msao_safe_accel", "msao_safe_velocity",
    "acceleration_limit_mess_enable", "acceleration_limit_mess", "speed_limit_to_height_enable", "speed_limit_to_height",
    "inner_wall_speed", "outer_wall_speed", "sparse_infill_speed", "internal_solid_infill_speed", "vertical_shell_speed",
    "top_surface_speed", "support_speed", "support_object_xy_distance", "support_object_first_layer_gap", "support_interface_speed",
    "bridge_speed", "internal_bridge_speed", "gap_infill_speed", "travel_speed", "travel_speed_z", "initial_layer_speed",
    "outer_wall_acceleration", "initial_layer_acceleration", "top_surface_acceleration", "default_acceleration","skirt_type", "skirt_loops", "skirt_speed","min_skirt_length", "skirt_distance", "skirt_height", "draft_shield",
    "brim_width", "brim_object_gap", "brim_type", "brim_ears_max_angle", "brim_ears_detection_length", "enable_support", "support_type", "support_threshold_angle", "enforce_support_layers",
    "raft_layers", "raft_first_layer_density", "raft_first_layer_expansion", "raft_contact_distance", "raft_expansion",
    "support_base_pattern", "support_base_pattern_tree","support_base_pattern_spacing", "support_expansion", "support_style",
    "independent_support_layer_height","ironing_support_layer","tree_hybrid_cross_height",
    "support_angle", "support_interface_top_layers", "support_interface_bottom_layers",
    "support_interface_pattern", "support_interface_spacing", "support_interface_loop_pattern","support_interface_min_area",
    "support_top_z_distance", "support_on_build_plate_only","support_critical_regions_only", "bridge_no_support", "thick_bridges", "thick_internal_bridges","dont_filter_internal_bridges", "max_bridge_length", "print_sequence", "print_order", "support_remove_small_overhang",
    "filename_format", "wall_filament", "support_bottom_z_distance","minimum_support_area","support_xy_overrides_z",
    "sparse_infill_filament", "solid_infill_filament", "support_filament", "support_interface_filament","support_interface_not_for_body",
    "wait_for_temperature_after_toolchange",
    "ooze_prevention", "standby_temperature_delta", "preheat_temperature_delta", "preheat_time","preheat_steps", "interface_shells", "line_width", "initial_layer_line_width",
    "inner_wall_line_width", "outer_wall_line_width", "sparse_infill_line_width", "internal_solid_infill_line_width", "external_infill_margin",
    "top_surface_line_width", "support_line_width", "infill_wall_overlap","top_bottom_infill_wall_overlap", "bridge_flow", "internal_bridge_flow",
    "elefant_foot_compensation", "elefant_foot_compensation_layers", "xy_contour_compensation", "xy_hole_compensation", "resolution", "enable_prime_tower",
    "prime_tower_enhance_type","prime_tower_width","prime_tower_rib_wall","prime_tower_corner_rib_length","prime_tower_fillet_wall","prime_tower_skip_points","prime_tower_enable_framework", "prime_tower_brim_width","prime_volume","skeleton_flush_slowdown_speed",
    "bottom_fill_flush_layers", "top_fill_flush_layers",
    "wipe_tower_no_sparse_layers", "single_color_time_flush_tower", "compatible_printers", "compatible_printers_condition", "inherits",
    "flush_into_infill", "flush_into_objects", "flush_into_support", "flush_into_skeleton", "flush_into_solid_skeleton",
     "tree_support_branch_angle", "tree_support_angle_slow", "tree_support_wall_count", "tree_support_wall_count_tree", "tree_support_top_rate", "tree_support_branch_distance", "tree_support_tip_diameter",
     "tree_support_branch_diameter", "tree_support_branch_diameter_angle", "tree_support_branch_diameter_double_wall",
     "detect_narrow_internal_solid_infill", "detect_floating_vertical_shell",
     "gcode_add_line_number", "enable_arc_fitting","arc_tolerance", "precise_z_height", "infill_combination", /*"adaptive_layer_height",*/
     "support_bottom_interface_spacing", "enable_overhang_speed", "slowdown_for_curled_perimeters", "overhang_1_4_speed", "overhang_2_4_speed", "overhang_3_4_speed", "overhang_4_4_speed","overhang_totally_speed",
     "initial_layer_infill_speed", "only_one_wall_top", 
     "timelapse_type",
     "wall_generator", "wall_transition_length", "wall_transition_filter_deviation", "wall_transition_angle",
     "wall_distribution_count", "min_feature_size", "min_bead_width", "post_process", "min_length_factor",
     "small_perimeter_speed", "small_perimeter_threshold", "z_direction_outwall_speed_continuous",
     "bridge_angle", "filter_out_gap_fill", "travel_acceleration","initial_layer_travel_acceleration", "inner_wall_acceleration", "min_width_top_surface",
     "default_jerk", "outer_wall_jerk", "inner_wall_jerk", "infill_jerk", "top_surface_jerk", "initial_layer_jerk","travel_jerk",
     "top_solid_infill_flow_ratio","bottom_solid_infill_flow_ratio","only_one_wall_first_layer", "print_flow_ratio", "seam_gap",
     "role_based_wipe_speed", "wipe_speed", "accel_to_decel_enable","travel_short_distance_acceleration", "travel_short_distance_threshold","accel_to_decel_factor", "wipe_on_loops", "wipe_before_external_loop",
     "bridge_density", "precise_outer_wall", "wall_wall_overlap", "overhang_speed_classic", "bridge_acceleration",
     "sparse_infill_acceleration", "internal_solid_infill_acceleration", "tree_support_adaptive_layer_height", "tree_support_auto_brim", 
     "tree_support_brim_width", "gcode_comments", "gcode_label_objects",
     "initial_layer_travel_speed", "exclude_object", "slow_down_layers", "infill_anchor", "infill_anchor_max","initial_layer_min_bead_width",
     "make_overhang_printable", "make_overhang_printable_angle", "make_overhang_printable_hole_size" ,"notes",
     "wipe_tower_cone_angle", "wipe_tower_extra_spacing", "prime_tower_start_ironing", "prime_tower_start_offset", "wipe_tower_wipe_before_nozzle_change", "wipe_tower_max_purge_speed", "wipe_tower_filament", "wiping_volumes_extruders","wipe_tower_bridging","wipe_tower_extra_flow", "wipe_tower_extra_interlayer_wipe_layers", "single_extruder_multi_material_priming","purge_in_prime_tower",
     "bottom_fill_flush_layers", "top_fill_flush_layers",
     "wipe_tower_rotation_angle", "tree_support_branch_distance_organic", "tree_support_branch_diameter_organic", "tree_support_branch_angle_organic",
     "tree_support_organic_validate_repair",
     "hole_to_polyhole", "hole_to_polyhole_threshold", "hole_to_polyhole_twisted", "mmu_segmented_region_max_width", "mmu_segmented_region_interlocking_depth",
     "small_area_infill_flow_compensation", "small_area_infill_flow_compensation_model",
     "seam_slope_type", "seam_slope_conditional", "scarf_angle_threshold", "scarf_joint_speed", "scarf_joint_flow_ratio", "seam_slope_start_height", "seam_slope_entire_loop", "seam_slope_min_length", "seam_slope_steps", "seam_slope_inner_walls", "scarf_overhang_threshold",
     "interlocking_beam", "interlocking_orientation", "interlocking_beam_layer_count", "interlocking_depth", "interlocking_boundary_avoidance", "interlocking_beam_width", "embedding_wall_into_infill", "automatic_extrusion_widths",
     // Mixed Filament Configuration
     "mixed_color_layer_height_a", "mixed_color_layer_height_b",
     "mixed_filament_gradient_mode", "mixed_filament_height_lower_bound", "mixed_filament_height_upper_bound",
     "mixed_filament_advanced_dithering", "mixed_filament_pointillism_pixel_size", "mixed_filament_pointillism_line_gap",
     "mixed_filament_surface_indentation", "mixed_filament_definitions",
     "dithering_z_step_size", "dithering_local_z_mode", "dithering_step_painted_zones_only",
     "print_extruder_id", "print_extruder_variant", "print_nozzle_variant", "print_nozzle_types",
#ifdef SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT
     "enable_retraction_distance_when_cut_override", "retraction_distance_when_cut_override",
#endif // SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT
};

static std::vector<std::string> s_Preset_filament_options {
    "filament_extruder_compatibility", "filament_allowed_nozzle_variants",
    /*"filament_colour", */ "default_filament_colour","required_nozzle_HRC","filament_diameter", "pellet_flow_coefficient", "filament_type", "filament_soluble", "filament_is_support", "filament_max_volumetric_speed", "filament_adhesiveness_category",
    "filament_flow_ratio", "filament_density", "filament_cost", "filament_minimal_purge_on_wipe_tower", "filament_pre_flush_volume", "filament_pre_flush_speed_ratio", "filament_pre_flush_tower_time", "filament_pre_flush_tower_volume",
    wipe_tower_bridge_span_keys[0], wipe_tower_bridge_span_keys[1],
    wipe_tower_bridge_span_keys[2], wipe_tower_bridge_span_keys[3],
    "nozzle_temperature", "nozzle_temperature_initial_layer","material_flow_dependent_temperature","material_flow_temp_graph",
    // BBS
    "cool_plate_temp", "eng_plate_temp", "hot_plate_temp", "textured_plate_temp", "cool_plate_temp_initial_layer", "eng_plate_temp_initial_layer", "hot_plate_temp_initial_layer","textured_plate_temp_initial_layer", "epoxy_resin_plate_temp","epoxy_resin_plate_temp_initial_layer", "customized_plate_temp","customized_plate_temp_initial_layer",
    // "bed_type",
    //BBS:temperature_vitrification
    "temperature_vitrification", "reduce_fan_stop_start_freq", "slow_down_for_layer_cooling", "dont_slow_down_outer_wall", "fan_min_speed",
    "cooling_slowdown_logic", "cooling_perimeter_transition_distance",
    "fan_max_speed", "enable_overhang_bridge_fan", "overhang_fan_speed", "overhang_fan_threshold", "close_fan_the_first_x_layers", "full_fan_speed_layer", "fan_cooling_layer_time", "slow_down_layer_time", "slow_down_min_speed",
    "filament_start_gcode", "filament_end_gcode",
    //exhaust fan control
    "activate_air_filtration","during_print_exhaust_fan_speed","complete_print_exhaust_fan_speed",
    // Retract overrides
    "filament_retraction_length", "filament_z_hop", "filament_z_hop_types", "filament_retract_lift_above", "filament_retract_lift_below", "filament_retract_lift_enforce", "filament_retraction_speed", "filament_deretraction_speed", "filament_retract_restart_extra", "filament_retraction_minimum_travel",
    "filament_retract_when_changing_layer", "filament_wipe", "filament_retract_before_wipe","filament_retract_length_toolchange", "filament_retract_restart_extra_toolchange",
    // Profile compatibility
    "filament_vendor", "compatible_prints", "compatible_prints_condition", "compatible_printers", "compatible_printers_condition", "inherits",
    //BBS
    "filament_wipe_distance", "additional_cooling_fan_speed", 
    "enable_special_area_additional_cooling_fan", "cool_cds_fan_start_at_height","cool_special_cds_fan_speed",
    "nozzle_temperature_range_low", "nozzle_temperature_range_high",
    //SoftFever
    "enable_pressure_advance", "pressure_advance","chamber_temperature", "filament_shrink", "support_material_interface_fan_speed", "filament_notes","filament_shrinkage_compensation_z"/*,"filament_seam_gap"*/,
    "filament_loading_speed", "filament_loading_speed_start", "filament_load_time",
    "filament_unloading_speed", "filament_unloading_speed_start", "filament_unload_time", "filament_toolchange_delay", "filament_cooling_moves", "filament_stamping_loading_speed", "filament_stamping_distance",
    "filament_cooling_initial_speed","filament_cooling_final_speed", "filament_ramming_parameters",
    "filament_multitool_ramming", "filament_multitool_ramming_volume", "filament_multitool_ramming_flow", "activate_chamber_temp_control","activate_chamber_layer",
    "filament_long_retractions_when_cut", "filament_retraction_distances_when_cut", "idle_temperature",
    "filament_extruder_variant", "filament_nozzle_variant", "filament_nozzle_types"
    };

static std::vector<std::string> s_Preset_machine_limits_options {
    "machine_max_acceleration_extruding", "machine_max_acceleration_retracting", "machine_max_acceleration_travel",
    "machine_max_acceleration_x", "machine_max_acceleration_y", "machine_max_acceleration_z", "machine_max_acceleration_e",
    "machine_max_speed_x", "machine_max_speed_y", "machine_max_speed_z", "machine_max_speed_e",
    "machine_min_extruding_rate", "machine_min_travel_rate",
    "machine_max_jerk_x", "machine_max_jerk_y", "machine_max_jerk_z", "machine_max_jerk_e",
};

static std::vector<std::string> s_Preset_printer_options {
    "printer_technology",
    "printable_area", "extruder_printable_area", "extruder_printable_height", "bed_exclude_area","bed_custom_texture", "bed_custom_model", "gcode_flavor","prime_tower_position_type",
    "fan_kickstart", "fan_speedup_time", "fan_speedup_overhangs",
    "time_flush_interval", "time_flush_gcode",
    "single_extruder_multi_material", "manual_filament_change", "machine_start_gcode", "machine_end_gcode", "before_layer_change_gcode", "printing_by_object_gcode", "layer_change_gcode", "time_lapse_gcode", "change_filament_gcode", "change_extrusion_role_gcode",
    "printer_model", "printer_variant", "multi_diameter_base_variant", "printer_nozzle_diameter_mode",
    "printer_extruder_id", "printer_extruder_variant", "printer_nozzle_types",
    "extruder_variant_list", "extruder_type", "default_nozzle_volume_type",
    "support_filament_nozzle_mapping", "printable_height", "extruder_clearance_radius", "extruder_clearance_height_to_lid", "extruder_clearance_height_to_rod",
    "nozzle_height",
    "nozzle_variant_ids", "nozzle_variant_diameters", "nozzle_variant_volume_types",
    "nozzle_variant_extruder_ids", "nozzle_variant_indices",
    "printer_nozzle_variant",
    "default_print_profile", "inherits",
    "silent_mode","curr_bed_type",
    // Creality
    "color_bed_exclude_area", "machine_ptc_exist", "machine_is_belt", "belt_Z_offset",
    // BBS
    "scan_first_layer", "machine_load_filament_time", "machine_unload_filament_time", "machine_tool_change_time","time_cost", "bed_temperature_mode","machine_pause_gcode", "template_custom_gcode",
    "nozzle_type", "nozzle_hrc","auxiliary_fan", "nozzle_volume","upward_compatible_machine", "z_hop_types","travel_slope", "retract_lift_enforce","support_chamber_temp_control","support_air_filtration","printer_structure",
    "best_object_pos","head_wrap_detect_zone", 
    "machine_LED_light_exist", "machine_platform_motion_enable", "printer_structure",
    //SoftFever
    "host_type", "print_host", "printhost_apikey", "bbl_use_printhost",
    "print_host_webui",
    "printhost_cafile","printhost_port","printhost_authorization_type",
    "printhost_user", "printhost_password", "printhost_ssl_ignore_revoke", "thumbnails", "thumbnails_format",
    "use_firmware_retraction", "use_relative_e_distances", "printer_notes",
    "cooling_tube_retraction",
    "cooling_tube_length", "high_current_on_filament_swap", "parking_pos_retraction", "extra_loading_move", "no_prime_tower_retract_restart_extra", "purge_in_prime_tower", "prime_tower_toolchange_at_start", "enable_filament_ramming",
    "z_offset", "disable_m73", "preferred_orientation", "emit_machine_limits_to_gcode",
                             "pellet_modded_printer", "support_multi_bed_types", "bed_mesh_min", "bed_mesh_max", "bed_mesh_probe_distance",
                             "adaptive_bed_mesh_margin", "enable_long_retraction_when_cut", "long_retractions_when_cut",
                             "retraction_distances_when_cut", "creality_flush_time", "filament_can_change", "default_flush_multiplier", "flush_box_first_clean_length", "flush_box_need_clean_length", "flush_box_need_clean_length_max", "multicolor_method",
                             "pathological_segment_protection_enable",
                             "xy_step_dist", "e_step_dist", "mcu_pool_total",
                             "nozzle_pool_total"
    };

static std::vector<std::string> s_Preset_sla_print_options {
    "layer_height",
    "faded_layers",
    "supports_enable",
    "support_head_front_diameter",
    "support_head_penetration",
    "support_head_width",
    "support_pillar_diameter",
    "support_small_pillar_diameter_percent",
    "support_max_bridges_on_pillar",
    "support_pillar_connection_mode",
    "support_buildplate_only",
    "support_pillar_widening_factor",
    "support_base_diameter",
    "support_base_height",
    "support_base_safety_distance",
    "support_critical_angle",
    "support_max_bridge_length",
    "support_max_pillar_link_distance",
    "support_object_elevation",
    "support_points_density_relative",
    "support_points_minimal_distance",
    "slice_closing_radius",
    "pad_enable",
    "pad_wall_thickness",
    "pad_wall_height",
    "pad_brim_size",
    "pad_max_merge_distance",
    // "pad_edge_radius",
    "pad_wall_slope",
    "pad_object_gap",
    "pad_around_object",
    "pad_around_object_everywhere",
    "pad_object_connector_stride",
    "pad_object_connector_width",
    "pad_object_connector_penetration",
    "hollowing_enable",
    "hollowing_min_thickness",
    "hollowing_quality",
    "hollowing_closing_distance",
    "filename_format",
    "default_sla_print_profile",
    "compatible_printers",
    "compatible_printers_condition",
    "inherits"
};

static std::vector<std::string> s_Preset_sla_material_options {
    "material_colour",
    "material_type",
    "initial_layer_height",
    "bottle_cost",
    "bottle_volume",
    "bottle_weight",
    "material_density",
    "exposure_time",
    "initial_exposure_time",
    "material_correction",
    "material_correction_x",
    "material_correction_y",
    "material_correction_z",
    "material_vendor",
    "material_print_speed",
    "default_sla_material_profile",
    "compatible_prints", "compatible_prints_condition",
    "compatible_printers", "compatible_printers_condition", "inherits"
};

static std::vector<std::string> s_Preset_sla_printer_options {
    "printer_technology",
    "printable_area","bed_custom_texture", "bed_custom_model", "printable_height",
    "display_width", "display_height", "display_pixels_x", "display_pixels_y",
    "display_mirror_x", "display_mirror_y",
    "display_orientation",
    "fast_tilt_time", "slow_tilt_time", "area_fill",
    "relative_correction",
    "relative_correction_x",
    "relative_correction_y",
    "relative_correction_z",
    "absolute_correction",
    "elefant_foot_compensation",
    "elefant_foot_min_width",
    "gamma_correction",
    "min_exposure_time", "max_exposure_time",
    "min_initial_exposure_time", "max_initial_exposure_time",
    "inherits"
};

const std::vector<std::string>& Preset::print_options()          { return s_Preset_print_options; }
const std::vector<std::string>& Preset::filament_options()       { return s_Preset_filament_options; }
const std::vector<std::string>& Preset::machine_limits_options() { return s_Preset_machine_limits_options; }
// The following nozzle options of a printer profile will be adjusted to match the size
// of the nozzle_diameter vector.
const std::vector<std::string>& Preset::nozzle_options()         { return print_config_def.extruder_option_keys(); }
const std::vector<std::string>& Preset::sla_print_options()      { return s_Preset_sla_print_options; }
const std::vector<std::string>& Preset::sla_material_options()   { return s_Preset_sla_material_options; }
const std::vector<std::string>& Preset::sla_printer_options()    { return s_Preset_sla_printer_options; }

const std::vector<std::string>& Preset::printer_options()
{
    static std::vector<std::string> s_opts = [](){
        std::vector<std::string> opts = s_Preset_printer_options;
        append(opts, s_Preset_machine_limits_options);
        append(opts, Preset::nozzle_options());
        return opts;
    }();
    return s_opts;
}

const std::vector<std::string>& Preset::machine_options()
{
    static std::vector<std::string> s_opts = []() {
        std::vector<std::string> opts = s_Preset_printer_options;
        append(opts, s_Preset_machine_limits_options);
        return opts;
    }();
    return s_opts;
}


PresetCollection::PresetCollection(Preset::Type type, const std::vector<std::string> &keys, const Slic3r::StaticPrintConfig &defaults, const std::string &default_name) :
    m_type(type),
    m_edited_preset(type, "", false),
    m_saved_preset(type, "", false),
    m_idx_selected(0)
{
    // Insert just the default preset.
    this->add_default_preset(keys, defaults, default_name);
    m_edited_preset.config.apply(m_presets.front().config);
    update_saved_preset_from_current_preset();
}

 //BBS: add operator= implemention
PresetCollection& PresetCollection::operator=(const PresetCollection &rhs)
{
    m_type = rhs.m_type;
    m_owner = rhs.m_owner;
    m_presets = rhs.m_presets;
    m_map_alias_to_profile_name = rhs.m_map_alias_to_profile_name;
    m_map_system_profile_renamed = rhs.m_map_system_profile_renamed;
    m_edited_preset = rhs.m_edited_preset;
    m_saved_preset = rhs.m_saved_preset;
    m_idx_selected = rhs.m_idx_selected;
    m_default_suppressed = rhs.m_default_suppressed;
    m_num_default_presets = rhs.m_num_default_presets;
    m_dir_path = rhs.m_dir_path;

    return *this;
}

void PresetCollection::reset(bool delete_files)
{
    //BBS: add lock logic for sync preset in background
    lock();
    if (m_presets.size() > m_num_default_presets) {
        if (delete_files) {
            // Erase the preset files.
            for (Preset &preset : m_presets)
                if (! preset.is_default && ! preset.is_external && ! preset.is_system) {
                    //BBS remove idx and ini files
                    preset.remove_files();
                }
        }
        // Don't use m_presets.resize() here as it requires a default constructor for Preset.
        m_presets.erase(m_presets.begin() + m_num_default_presets, m_presets.end());
        this->select_preset(0);
    }
    //BBS: add lock logic for sync preset in background
    unlock();
    m_map_alias_to_profile_name.clear();
    m_map_system_profile_renamed.clear();
}

void PresetCollection::add_default_preset(const std::vector<std::string> &keys, const Slic3r::StaticPrintConfig &defaults, const std::string &preset_name)
{
    // Insert just the default preset.
    m_presets.emplace_back(Preset(this->type(), preset_name, true));
    m_presets.back().config.apply_only(defaults, keys.empty() ? defaults.keys() : keys);
    m_presets.back().loaded = true;
    ++ m_num_default_presets;
}

// Load all presets found in dir_path.
// Throws an exception on error.
void PresetCollection::load_presets(
    const std::string &dir_path, const std::string &subdir,
    PresetsConfigSubstitutions& substitutions, ForwardCompatibilitySubstitutionRule substitution_rule)
{
    // Don't use boost::filesystem::canonical() on Windows, it is broken in regard to reparse points,
    // see https://github.com/prusa3d/PrusaSlicer/issues/732
    boost::filesystem::path dir = boost::filesystem::absolute(boost::filesystem::path(dir_path) / subdir).make_preferred();

    // Load custom roots first
    if (fs::exists(dir / "base")) {
        load_presets(dir.string(), "base", substitutions, substitution_rule);
    }

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" enter, load presets from %1%, current type %2%")%dir %Preset::get_type_string(m_type);
    //BBS do not parse folder if not exists
    m_dir_path = dir.string();
    if (!fs::exists(dir)) {
        fs::create_directory(dir);
        return;
    }

    std::string errors_cummulative;
    // Store the loaded presets into a new vector, otherwise the binary search for already existing presets would be broken.
    // (see the "Preset already present, not loading" message).
    std::deque<Preset> presets_loaded;
    //BBS: change to json format
    for (auto &dir_entry : boost::filesystem::directory_iterator(dir))
    {
        std::string file_name = dir_entry.path().filename().string();
        //if (Slic3r::is_ini_file(dir_entry)) {
        if (Slic3r::is_json_file(file_name)) {
            // Remove the .ini suffix.
            std::string name = file_name.substr(0, file_name.size() - 5);
            try {
                Preset preset(m_type, name, false);
                preset.file = dir_entry.path().string();
                // Load the preset file, apply preset values on top of defaults.
                try {
                    fs::path idx_path(preset.file);
                    idx_path.replace_extension(".info");
                    if (fs::exists(idx_path)) {
                        preset.load_info(idx_path.string());
                    }
                    DynamicPrintConfig config;
                    //BBS: change to json format
                    //ConfigSubstitutions config_substitutions = config.load_from_ini(preset.file, substitution_rule);
                    std::map<std::string, std::string> key_values;
                    std::string reason;
                    ConfigSubstitutions config_substitutions = config.load_from_json(preset.file, substitution_rule, key_values, reason);
                    const auto stored_name = key_values.find(BBL_JSON_KEY_NAME);
                    name = PresetSyncUtils::loaded_name(file_name,
                        stored_name == key_values.end() ? std::string() : stored_name->second, equivalent_preset_filename);
                    preset.name = name;
                    if (this->find_preset(name, false)) {
                        BOOST_LOG_TRIVIAL(warning) << "Preset already present, not loading: " << name;
                        continue;
                    }
                    if (! config_substitutions.empty())
                        substitutions.push_back({ preset.name, m_type, PresetConfigSubstitutions::Source::UserFile, preset.file, std::move(config_substitutions) });
                    if (!reason.empty()) {
                        if (is_nozzle_parameter_schema_error(reason)) {
                            ++m_errors;
                            BOOST_LOG_TRIVIAL(error) << "Invalid nozzle parameter schema in " << preset.file << ": " << reason;
                            continue;
                        }
                        if (reason.find("Invalid filament constraint: ") != std::string::npos) {
                            ++m_errors;
                            BOOST_LOG_TRIVIAL(error) << "Invalid filament constraint in " << preset.file << ": " << reason;
                            continue;
                        }
                        if (DataMigration::preserves_user_presets(std::filesystem::u8path(data_dir()))) continue;
                    fs::path file_path(preset.file);
                        if (fs::exists(file_path))
                            fs::remove(file_path);
                        file_path.replace_extension(".info");
                        if (fs::exists(file_path))
                            fs::remove(file_path);
                        BOOST_LOG_TRIVIAL(error) << boost::format("parse config %1% failed")%preset.file;
                        ++m_errors;
                        continue;
                    }

                    std::string version_str = key_values[BBL_JSON_KEY_VERSION];
                    boost::optional<Semver> version = Semver::parse(version_str);
                    if (!version) continue;
                    preset.version = *version;

                    if (key_values.find(BBL_JSON_KEY_FILAMENT_ID) != key_values.end())
                        preset.filament_id = key_values[BBL_JSON_KEY_FILAMENT_ID];
                    if (key_values.find(BBL_JSON_KEY_IS_CUSTOM) != key_values.end())
                        preset.custom_defined = key_values[BBL_JSON_KEY_IS_CUSTOM];
                    if (key_values.find(BBL_JSON_KEY_DESCRIPTION) != key_values.end())
                        preset.description = key_values[BBL_JSON_KEY_DESCRIPTION];
                    if (key_values.find("instantiation") != key_values.end())
                        preset.is_visible = key_values["instantiation"] != "false";

                    if (m_type == Preset::TYPE_FILAMENT) {
                        try {
                            validate_filament_constraint_cardinality(config, 1);
                        } catch (const ConfigurationError &err) {
                            ++m_errors;
                            BOOST_LOG_TRIVIAL(error) << "Invalid filament constraint in " << preset.file << ": " << err.what();
                            continue;
                        }
                    }
                    migrate_user_preset_config(config);
                    //BBS: use inherit config as the base
                    Preset* inherit_preset = nullptr;
                    ConfigOption* inherits_config = config.option(BBL_JSON_KEY_INHERITS);

                    // check inherits_config
                    if (inherits_config) {
                        ConfigOptionString * option_str = dynamic_cast<ConfigOptionString *> (inherits_config);
                        std::string inherits_value = option_str->value;
                        inherit_preset = this->find_preset(inherits_value, false, true);
                    } else {
                        ;
                    }
                    const Preset& default_preset = this->default_preset_for(config);
                    if (inherit_preset) {
                        validate_nozzle_parameter_inheritance(inherit_preset->config, config);
                        preset.config = inherit_preset->config;
                        preset.filament_id = inherit_preset->filament_id;
                    }
                    else {
                        // We support custom root preset now
                        auto inherits_config2 = dynamic_cast<ConfigOptionString *>(inherits_config);
                        if ((inherits_config2 && !inherits_config2->value.empty()) && !preset.is_custom_defined()) {
                            BOOST_LOG_TRIVIAL(error) << boost::format("can not find parent for config %1%!")%preset.file;
                            ++m_errors;
                            continue;
                        }
                        // Find a default preset for the config. The PrintPresetCollection provides different default preset based on the "printer_technology" field.
                        preset.config = default_preset.config;
                        prepare_type_nozzle_preset_defaults(preset.config, config, m_type);
                    }
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " load preset: " << name << " and filament_id: " << preset.filament_id
                                            << " and base_id: " << preset.base_id;
                    if (preset.type == Preset::Type::TYPE_PRINTER && preset.inherits().empty() && preset.m_is_user_printer_hidden) {
                        if (config.has("printable_area")) {
                            if (dynamic_cast<const ConfigOptionPoints*>(config.option("printable_area"))->values.size() != 4) {
                                config.erase("printable_area");
                            }
                        }
                    }
                    preset.config.apply(std::move(config));
                    if (m_type == Preset::TYPE_PRINT)
                        adapt_related_k3_process(m_owner, preset.config, preset.base_id);
                    normalize_loaded_preset(preset.config, m_type);
                    Preset::normalize(preset.config);
                    // Report configuration fields, which are misplaced into a wrong group.
                    std::string incorrect_keys = Preset::remove_invalid_keys(preset.config, default_preset.config);
                    if (!incorrect_keys.empty()) {
                        ++m_errors;
                        BOOST_LOG_TRIVIAL(error)
                            << "Error in a preset file: The preset \"" << preset.file
                            << "\" contains the following incorrect keys: " << incorrect_keys << ", which were removed";
                    }
                    preset.loaded = true;
                    //BBS: add some workaround for previous incorrect settings
                    if ((!preset.setting_id.empty())&&(preset.setting_id == preset.base_id))
                        preset.setting_id.clear();
                    //BBS: add config related logs
                    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", preset type %1%, name %2%, path %3%, is_system %4%, is_default %5% is_visible %6%")%Preset::get_type_string(m_type) %preset.name %preset.file %preset.is_system %preset.is_default %preset.is_visible;
                    // add alias for custom filament preset
                    set_custom_preset_alias(preset);
                } catch (const std::ifstream::failure &err) {
                    ++m_errors;
                    BOOST_LOG_TRIVIAL(error) << boost::format("The user-config cannot be loaded: %1%. Reason: %2%")%preset.file %err.what();
                    if (DataMigration::preserves_user_presets(std::filesystem::u8path(data_dir()))) continue;
                    fs::path file_path(preset.file);
                    if (fs::exists(file_path))
                        fs::remove(file_path);
                    file_path.replace_extension(".info");
                    if (fs::exists(file_path))
                        fs::remove(file_path);
                    //throw Slic3r::RuntimeError(std::string("The selected preset cannot be loaded: ") + preset.file + "\n\tReason: " + err.what());
                } catch (const std::runtime_error &err) {
                    ++m_errors;
                    BOOST_LOG_TRIVIAL(error) << boost::format("Failed loading the user-config file: %1%. Reason: %2%")%preset.file %err.what();
                    //throw Slic3r::RuntimeError(std::string("Failed loading the preset file: ") + preset.file + "\n\tReason: " + err.what());
                    if (is_nozzle_parameter_schema_error(err.what())) continue;
                    if (DataMigration::preserves_user_presets(std::filesystem::u8path(data_dir()))) continue;
#ifdef _WIN32
                    std::string path = fs::path(preset.file).parent_path().string();
                    std::string cmd1 = "takeown /f \"" + path + "\" /r /d y";
                    std::string cmd2 = "icacls \"" + preset.file + "\" /grant administrators:F /t";
                    std::string cmd3 = "del /f /q \"" + preset.file + "\"";
                    std::string cmd  = cmd1 + " && " + cmd2 + " && " + cmd3;
                    int ret  = system(cmd.c_str());
                    BOOST_LOG_TRIVIAL(warning) << boost::format("Failed loading the user-config file: %1%. system cmd:%2%, ret=%3%")%preset.file %cmd %ret;
#endif // _WIN32
                    fs::path file_path(preset.file);
                    if (fs::exists(file_path))
                        fs::remove(file_path);
                    file_path.replace_extension(".info");
                    if (fs::exists(file_path))
                        fs::remove(file_path);
                }
                presets_loaded.emplace_back(preset);
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << __LINE__ << " load config successful and preset name is:" << preset.name;
            } catch (const std::runtime_error &err) {
                errors_cummulative += err.what();
                errors_cummulative += "\n";
            }
        }
    }
    if (presets_loaded.size() > 0)
        m_presets.insert(m_presets.end(), std::make_move_iterator(presets_loaded.begin()), std::make_move_iterator(presets_loaded.end()));
    std::sort(m_presets.begin() + m_num_default_presets, m_presets.end());
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": loaded %1% presets from %2%, type %3%")%presets_loaded.size() %dir %Preset::get_type_string(m_type);
    //this->select_preset(first_visible_idx());
    if (! errors_cummulative.empty())
        throw Slic3r::RuntimeError(errors_cummulative);
}

//BBS: add function to generate differed preset for save
//the pointer should be freed by the caller
Preset* PresetCollection::get_preset_differed_for_save(Preset& preset)
{
    if (preset.is_system || preset.is_default)
        return nullptr;

    Preset* new_preset = new Preset();
    *new_preset = preset;

    //BBS: only save difference for user preset
    std::string& inherits = preset.inherits();
    Preset* parent_preset = nullptr;
    if (!inherits.empty()) {
        parent_preset = this->find_preset(inherits, false, true);
    }
    if (parent_preset) {
        DynamicPrintConfig temp_config;
        std::vector<std::string> dirty_options = preset.config.diff(parent_preset->config);

        for (auto option: dirty_options)
        {
            ConfigOption *opt_src = preset.config.option(option);
            ConfigOption *opt_dst = temp_config.option(option, true);
            opt_dst->set(opt_src);
        }
        new_preset->config = temp_config;
    }

    return new_preset;
}

//BBS:get the differencen values to update
int PresetCollection::get_differed_values_to_update(Preset& preset, std::map<std::string, std::string>& key_values)
{
    if (preset.is_system || preset.is_default || preset.is_project_embedded) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(" Error: not a user preset! Should not happen, name %1%") %preset.name;
        ++m_errors;
        return -1;
    }

    //BBS: only save difference for user preset
    std::string& inherit_preset = preset.inherits();
    Preset* parent_preset = nullptr;
    if (!inherit_preset.empty()) {
        parent_preset = this->find_preset(inherit_preset, false, true);
    }
    if (parent_preset) {
        DynamicPrintConfig temp_config;
        std::vector<std::string> dirty_options = preset.config.diff(parent_preset->config);

        for (auto option: dirty_options)
        {
            ConfigOption *opt_src = preset.config.option(option);
            if (opt_src)
                key_values[option] = opt_src->serialize();
        }
    }
    else {
        for (auto iter = preset.config.cbegin(); iter != preset.config.cend(); ++iter)
        {
            key_values[iter->first] = iter->second->serialize();
        }
    }

    //add other values
    key_values[BBL_JSON_KEY_VERSION] = preset.version.to_string();
    if (!preset.base_id.empty()) {
        key_values[BBL_JSON_KEY_BASE_ID] = preset.base_id;
    } else {
        key_values.erase(BBL_JSON_KEY_BASE_ID);
        if (get_preset_base(preset) == &preset && !preset.filament_id.empty()) {
            key_values[BBL_JSON_KEY_FILAMENT_ID] = preset.filament_id;
        }
    }
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " uploading user preset name is: " << preset.name << "and create filament_id is: " << preset.filament_id
                            << " and base_id is: " << preset.base_id;
    key_values[BBL_JSON_KEY_UPDATE_TIME] = std::to_string(preset.updated_time);
    key_values[BBL_JSON_KEY_TYPE] = Preset::get_iot_type_string(preset.type);
    return 0;
}

//BBS: save user presets to local
static bool is_legacy_k3_rename(const std::string &old_name, const Preset &source);
static void restore_legacy_k3_overrides(Preset::Type type, DynamicPrintConfig &target,
    const DynamicPrintConfig &project, const DynamicPrintConfig &source,
    const std::set<std::string> &different_settings);

void PresetCollection::load_project_embedded_presets(std::vector<Preset*>& project_presets, const std::string& type, PresetsConfigSubstitutions& substitutions, ForwardCompatibilitySubstitutionRule rule)
{
    std::string errors_cummulative;
    // Store the loaded presets into a new vector, otherwise the binary search for already existing presets would be broken.
    // (see the "Preset already present, not loading" message).
    std::deque<Preset> presets_loaded;
    std::vector<Preset*>::iterator it;

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, type %1% , total preset counts %2%")%Preset::get_type_string(m_type) %project_presets.size();
    lock();
    for (it = project_presets.begin(); it != project_presets.end(); it++) {
        Preset* preset = *it;
        if (preset->type != Preset::get_type_from_string(type)) continue;
        if (!preset->is_project_embedded) continue;
        std::string name = preset->name;
        if (this->find_preset(name, false)) {
            BOOST_LOG_TRIVIAL(warning) << "Preset already present, not loading: " << name;
            continue;
        }
        try {
            DynamicPrintConfig config = preset->config;
            if (m_type == Preset::TYPE_FILAMENT)
                validate_filament_constraint_cardinality(config, 1);
            if (preset->loading_substitutions && ! preset->loading_substitutions->empty()) {
                substitutions.push_back({ preset->name, m_type, PresetConfigSubstitutions::Source::ProjectFile, preset->name, std::move(*(preset->loading_substitutions))});
                free(preset->loading_substitutions);
                preset->loading_substitutions = NULL;
            }
            //BBS: use inherit config as the base
            Preset* inherit_preset = nullptr;
            bool legacy_k3 = false;
            ConfigOption* inherits_config = config.option(BBL_JSON_KEY_INHERITS);
            if (inherits_config) {
                ConfigOptionString * option_str = dynamic_cast<ConfigOptionString *> (inherits_config);
                std::string inherits_value = option_str->value;
                /*size_t pos = inherits_value.find_first_of('*');
                if (pos != std::string::npos) {
                    inherits_value.replace(pos, 1, 1, '~');
                    option_str->value = inherits_value;
                }*/
                option_str->value = this->canonical_preset_name(inherits_value);
                inherit_preset = this->find_preset(option_str->value, false, true);
                legacy_k3 = inherit_preset && is_legacy_k3_rename(inherits_value, *inherit_preset);
            }
            const Preset& default_preset = this->default_preset_for(config);
            if (inherit_preset) {
                validate_nozzle_parameter_inheritance(inherit_preset->config, config);
                preset->config = inherit_preset->config;
                preset->filament_id = inherit_preset->filament_id;
            }
            else {
                // Find a default preset for the config. The PrintPresetCollection provides different default preset based on the "printer_technology" field.
                preset->config = default_preset.config;
                prepare_type_nozzle_preset_defaults(preset->config, config, m_type);
                BOOST_LOG_TRIVIAL(warning) << boost::format("can not find parent for config %1%!")%preset->file;
                //continue;
            }
            preset->config.apply(config);
            if (legacy_k3) {
                const auto keys = config.keys();
                restore_legacy_k3_overrides(m_type, preset->config, config, inherit_preset->config,
                                            std::set<std::string>(keys.begin(), keys.end()));
            }
            normalize_loaded_preset(preset->config, m_type);
            Preset::normalize(preset->config);
            // Report configuration fields, which are misplaced into a wrong group.
            std::string incorrect_keys = Preset::remove_invalid_keys(preset->config, default_preset.config);
            if (!incorrect_keys.empty()) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << "Error in a preset file: The preset \"" << preset->name
                                         << "\" contains the following incorrect keys: " << incorrect_keys << ", which were removed";
            }
            preset->loaded = true;
            presets_loaded.emplace_back(*preset);
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", %1% got preset, name %2%, path %3%, is_system %4%, is_default %5% is_visible %6%")%Preset::get_type_string(m_type) %preset->name %preset->file %preset->is_system %preset->is_default %preset->is_visible;
        } catch (const std::runtime_error &err) {
            errors_cummulative += err.what();
            errors_cummulative += "\n";
        }
    }

    m_presets.insert(m_presets.end(), std::make_move_iterator(presets_loaded.begin()), std::make_move_iterator(presets_loaded.end()));
    std::sort(m_presets.begin() + m_num_default_presets, m_presets.end());
    //don't select it here
    //this->select_preset(first_visible_idx());
    unlock();

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, %1% got %2% presets, errors_cummulative %3%")%Preset::get_type_string(m_type) %presets_loaded.size() %errors_cummulative;
    if (! errors_cummulative.empty())
        throw Slic3r::RuntimeError(errors_cummulative);
}

//BBS: get project embedded presets from
std::vector<Preset*> PresetCollection::get_project_embedded_presets()
{
    std::vector<Preset*> project_presets;

    lock();
    for (Preset &preset : m_presets) {
        //if (preset.type != Preset::get_type_from_string(type)) continue;
        const bool selected_custom_printer = m_type == Preset::TYPE_PRINTER &&
            preset.name == get_selected_preset().name && !preset.is_system && !preset.is_default;
        if (!preset.is_project_embedded && !selected_custom_printer) continue;

        Preset &snapshot = selected_custom_printer ? get_edited_preset() : preset;
        Preset* new_preset = get_preset_differed_for_save(snapshot);
        if (new_preset == nullptr)
            continue;
        if (m_type == Preset::TYPE_PRINTER) {
            // Identity must survive even when no printing parameter differs from the parent.
            new_preset->config.opt_string("printer_settings_id", true) = snapshot.name;
            new_preset->config.opt_string("inherits", true) = snapshot.inherits();
            new_preset->is_project_embedded = true;
        }
        project_presets.push_back(new_preset);
    }
    unlock();
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, type %1% , total preset counts %2%")%Preset::get_type_string(m_type) %project_presets.size();
    return project_presets;
}

//BBS: reset project embedded presets
bool PresetCollection::reset_project_embedded_presets()
{
    std::deque<Preset>::iterator it = m_presets.begin();
    bool re_select = false;
    int count = -1;

    lock();
    while ( it!=m_presets.end() )
    {
        count++;
        //if (preset.type != Preset::get_type_from_string(type)) continue;
        if (it->is_project_embedded) {
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" type %1% , delete preset %2%")%Preset::get_type_string(m_type) % it->name;
            if ((!re_select) && (m_idx_selected == count))
                re_select = true;
            if (m_idx_selected > count) {
                m_idx_selected--;
                count--;
            }
            it = m_presets.erase(it);
        }
        else
            it++;
    }

    if (re_select)
        m_idx_selected = -1;

    unlock();

    return re_select;
}

void PresetCollection::set_sync_info_and_save(std::string name, std::string setting_id, std::string syncinfo, long long update_time, std::string user_id/* = ""*/)
{
    lock();
    for (auto it = m_presets.begin(); it != m_presets.end(); it++) {
        Preset* preset = &m_presets[it - m_presets.begin()];
        if (preset->name == name) {
            if (syncinfo.empty())
                preset->sync_info.clear();
            else
                preset->sync_info = syncinfo;
            if (get_preset_base(*preset) == preset) {
                for (auto & preset2 : m_presets)
                    if (preset2.inherits() == preset->name) {
                        preset2.base_id = setting_id;
                        preset2.save_info();
                    }
            }
            preset->setting_id = setting_id;
            if (!user_id.empty())
                preset->user_id = user_id;
            if (update_time > 0)
                preset->updated_time = update_time;
            preset->sync_info == "update" ? preset->save(nullptr) : preset->save_info();
            break;
        }
    }
    unlock();
}

bool PresetCollection::need_sync(std::string name, std::string setting_id, long long update_time)
{
    lock();
    Preset* preset = nullptr;
    if (!name.empty()) {
        preset = find_preset(name, false, true);
    } else {
        preset = find_preset_by_id(setting_id);
    }

    bool need   = preset == nullptr || preset->setting_id != setting_id || preset->updated_time < update_time;
    unlock();
    return need;
}

//BBS: get user presets
int PresetCollection::get_user_presets(PresetBundle *preset_bundle, std::vector<Preset> &result_presets)
{
    int count = 0;
    result_presets.clear();

    lock();
    for (Preset &preset : m_presets) {
        if (!preset.is_user()) continue;
        if (preset.base_id.empty() && preset.inherits() != "") continue;
        if (!preset.setting_id.empty() && preset.sync_info.empty()) continue;
        //if (!preset.is_bbl_vendor_preset(preset_bundle)) continue;
        if (preset.sync_info == "hold") continue;

        result_presets.push_back(preset);
        count++;
    }
    unlock();

    return count;
}

//BBS: update user presets directory
void PresetCollection::update_user_presets_directory(const std::string& dir_path, const std::string& type)
{
    boost::filesystem::path dir = boost::filesystem::absolute(boost::filesystem::path(dir_path) / type).make_preferred();

    if (!fs::exists(dir))
        fs::create_directory(dir);

    m_dir_path = dir.string();
}

// Creality: save system presets to local
void PresetCollection::save_system_preset(const std::string& dir_path, const std::string& type, Preset* preset)
{
    boost::filesystem::path dir = boost::filesystem::absolute(boost::filesystem::path(dir_path) / type).make_preferred();

    if (!fs::exists(dir))
        fs::create_directory(dir);

    m_dir_path   = dir.string();

    preset->sync_info.clear();
    preset->file = path_from_name(preset->name, false);
    preset->save(nullptr);
    //std::vector<std::string> delete_name_list;
    // std::map<std::string, Preset*>::iterator it;
    // for (it = my_presets.begin(); it != my_presets.end(); it++) {
    //for (auto it = m_presets.begin(); it != m_presets.end(); it++) {
    //    Preset* preset = &m_presets[it - m_presets.begin()];

    //    preset->sync_info.clear();
    //    preset->file = path_from_name(preset->name, false);
        //if (preset->is_custom_defined()) {
        //    preset->save(nullptr);
        //} else {
        //    // BBS: only save difference for user preset
        //    std::string inherits = Preset::inherits(preset->config);
        //    if (inherits.empty()) {
        //        preset->save(nullptr);
        //        continue;
        //    }
        //    Preset* parent_preset = this->find_preset(inherits, false, true);
        //    if (!parent_preset) {
        //        ++m_errors;
        //        BOOST_LOG_TRIVIAL(error) << __FUNCTION__
        //                                 << boost::format(" can not find parent preset for %1% , inherits %2%") % preset->name % inherits;
        //        continue;
        //    }

        //    if (preset->base_id.empty())
        //        preset->base_id = parent_preset->setting_id;
        //    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << preset->name << " filament_id: " << preset->filament_id
        //                            << " base_id: " << preset->base_id;
        //    preset->save(&(parent_preset->config));
    //    }
    //}

    //for (auto delete_name : delete_name_list) {
    //    this->delete_preset(delete_name);
    //}
    //delete_name_list.clear();

    return;
}

//BBS: save user presets to local
void PresetCollection::save_user_presets(const std::string& dir_path, const std::string& type, std::vector<std::string>& need_to_delete_list)
{
    boost::filesystem::path dir = boost::filesystem::absolute(boost::filesystem::path(dir_path) / type).make_preferred();

    if (!fs::exists(dir))
        fs::create_directory(dir);

    m_dir_path = dir.string();

    std::vector<std::string> delete_name_list;
    //std::map<std::string, Preset*>::iterator it;
    //for (it = my_presets.begin(); it != my_presets.end(); it++) {
    for (auto it = m_presets.begin(); it != m_presets.end(); it++) {
        Preset* preset = &m_presets[it - m_presets.begin()];
        if (!preset->is_user()) continue;
        if (preset->sync_info != "save") continue;
        preset->sync_info.clear();
        preset->file = path_for_preset(*preset);

        if (preset->is_custom_defined()) {
            preset->save(nullptr);
        } else {
            //BBS: only save difference for user preset
            std::string inherits = Preset::inherits(preset->config);
            if (inherits.empty()) {
                // We support custom root preset now
                //BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(" can not find inherits for %1% , should not happen")%preset->name;
                //// BBS add sync info
                //preset->sync_info = "delete";
                //need_to_delete_list.push_back(preset->setting_id);
                //delete_name_list.push_back(preset->name);
                preset->save(nullptr);
                continue;
            }
            Preset* parent_preset = this->find_preset(inherits, false, true);
            if (!parent_preset) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(" can not find parent preset for %1% , inherits %2%")%preset->name %inherits;
                continue;
            }

            if (preset->base_id.empty())
                preset->base_id = parent_preset->setting_id;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << preset->name << " filament_id: " << preset->filament_id << " base_id: " << preset->base_id;
            preset->save(&(parent_preset->config));
        }
    }

    for (auto delete_name: delete_name_list)
    {
        this->delete_preset(delete_name);
    }
    delete_name_list.clear();

    return;
}

//BBS: load one user preset from key-values
bool PresetCollection::load_user_preset(std::string name, std::map<std::string, std::string> preset_values, PresetsConfigSubstitutions& substitutions, ForwardCompatibilitySubstitutionRule rule)
{
    std::string errors_cummulative;
    // Store the loaded presets into a new vector, otherwise the binary search for already existing presets would be broken.
    // (see the "Preset already present, not loading" message).
    //std::deque<Preset> presets_loaded;
    int count = 0;

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" enter, name %1% , total value counts %2%")%name %preset_values.size();

    //if the version is not matching, skip it
    if (preset_values.find(BBL_JSON_KEY_VERSION) == preset_values.end()) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format("can not find version, not loading for user preset %1%")%name;
        return false;
    }
    std::string version_str = preset_values[BBL_JSON_KEY_VERSION];
    boost::optional<Semver> cloud_version = Semver::parse(version_str);
    if (!cloud_version) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format("invalid version %1%, not loading for user preset %2%")%version_str %name;
        return false;
    }

    //setting_id
    if (preset_values.find(BBL_JSON_KEY_SETTING_ID) == preset_values.end()) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format("can not find setting_id, not loading for user preset %1%")%name;
        return false;
    }
    std::string cloud_setting_id = preset_values[BBL_JSON_KEY_SETTING_ID];

    //update_time
    long long cloud_update_time = 0;
    if (preset_values.find(BBL_JSON_KEY_UPDATE_TIME) != preset_values.end()) {
        cloud_update_time = std::atoll(preset_values[BBL_JSON_KEY_UPDATE_TIME].c_str());
    }

    //user_id
    if (preset_values.find(BBL_JSON_KEY_USER_ID) == preset_values.end()) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format("can not find user_id, not loading for user preset %1%")%name;
        return false;
    }
    std::string cloud_user_id = preset_values[BBL_JSON_KEY_USER_ID];

    lock();
    //std::string name = preset->name;
    auto iter = this->find_preset_internal(name);
    bool need_update = false;
    bool check_gcode_repair = false;
    if ((iter != m_presets.end()) && (iter->name == name)) {
        BOOST_LOG_TRIVIAL(info) << "Found the Preset locally: " << name;
        const bool locally_dirty = iter->is_dirty || (m_edited_preset.name == name && m_edited_preset.is_dirty);
        if (cloud_update_time == iter->updated_time && cloud_setting_id == iter->setting_id &&
            (!iter->sync_info.empty() || locally_dirty)) {
            // An unchanged cloud revision must not clear pending local work.
            unlock();
            return false;
        }
        check_gcode_repair = m_type == Preset::TYPE_FILAMENT &&
            PresetSyncUtils::can_repair_gcode(cloud_update_time, iter->updated_time,
                cloud_setting_id, iter->setting_id, iter->sync_info, locally_dirty);
        //BBS: we should compare the time between cloud and local
        if ((cloud_update_time == 0) || (cloud_update_time < iter->updated_time) ||
            (cloud_update_time == iter->updated_time && cloud_setting_id == iter->setting_id && !check_gcode_repair)) {
            if (cloud_update_time < iter->updated_time)
                iter->sync_info = "update";
            else
                iter->sync_info.clear();
            // Fixup possible data lost
            iter->setting_id = cloud_setting_id;
            fs::path idx_file(iter->file);
            idx_file.replace_extension(".info");
            iter->save_info(idx_file.string());
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format("preset %1%'s update_time is eqaul or newer, cloud  update_time %2%, local update_time %3%")%name %cloud_update_time %iter->updated_time;
            unlock();
            return false;
        }
        else {
            //update the one from cloud which is newer
            need_update = true;
        }
    }

    // base_id
    if (preset_values.find(BBL_JSON_KEY_BASE_ID) == preset_values.end()) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format("can not find base_id, not loading for user preset %1%") % name;
        unlock();
        return false;
    }
    std::string cloud_base_id = preset_values[BBL_JSON_KEY_BASE_ID];

    //filament_id
    std::string cloud_filament_id;
    if ((m_type == Preset::TYPE_FILAMENT) && preset_values.find(BBL_JSON_KEY_FILAMENT_ID) != preset_values.end()) {
        cloud_filament_id = preset_values[BBL_JSON_KEY_FILAMENT_ID];
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << name << " filament_id: " << cloud_filament_id << " base_id: " << cloud_base_id;
    }

    DynamicPrintConfig new_config, cloud_config;
    try {
        ConfigSubstitutions config_substitutions = cloud_config.load_string_map(preset_values, rule);
        if (m_type == Preset::TYPE_FILAMENT)
            validate_filament_constraint_cardinality(cloud_config, 1);
        migrate_user_preset_config(cloud_config);
        if (! config_substitutions.empty())
            substitutions.push_back({ name, m_type, PresetConfigSubstitutions::Source::UserCloud, name, std::move(config_substitutions) });

        //BBS: use inherit config as the base
        Preset* inherit_preset = nullptr;
        ConfigOption* inherits_config = cloud_config.option(BBL_JSON_KEY_INHERITS);
        if (inherits_config) {
            ConfigOptionString * option_str = dynamic_cast<ConfigOptionString *> (inherits_config);
            std::string inherits_value = option_str->value;
            /*size_t pos = inherits_value.find_first_of('*');
            if (pos != std::string::npos) {
                inherits_value.replace(pos, 1, 1, '~');
                option_str->value = inherits_value;
            }*/
            inherit_preset = this->find_preset(inherits_value, false, true);
        }
        const Preset& default_preset = this->default_preset_for(cloud_config);
        if (inherit_preset) {
            validate_nozzle_parameter_inheritance(inherit_preset->config, cloud_config);
            new_config = inherit_preset->config;
            if (cloud_filament_id == "null") {
                cloud_filament_id = inherit_preset->filament_id;
            }
        }
        else {
            // We support custom root preset now
            auto inherits_config2 = dynamic_cast<ConfigOptionString *>(inherits_config);
            if (inherits_config2 && !inherits_config2->value.empty()) {
                //we should skip this preset here
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(", can not find inherit preset for user preset %1%, just skip")%name;
                unlock();
                return false;
            }
            // Find a default preset for the config. The PrintPresetCollection provides different default preset based on the "printer_technology" field.
            new_config = default_preset.config;
            prepare_type_nozzle_preset_defaults(new_config, cloud_config, m_type);
        }
        new_config.apply(std::move(cloud_config));
        if (m_type == Preset::TYPE_PRINT)
            adapt_related_k3_process(m_owner, new_config, cloud_base_id);
        normalize_loaded_preset(new_config, m_type);
        Preset::normalize(new_config);
        if (check_gcode_repair) {
            // Old cloud array serialization turned leading G-code comments into an
            // empty first element. Repair only those fields, preserving all other
            // local settings, even though the cloud revision has not changed.
            DynamicPrintConfig repaired_config = iter->config;
            bool repaired = false;
            for (const char* key : {"filament_start_gcode", "filament_end_gcode"}) {
                const auto* local = iter->config.option<ConfigOptionStrings>(key);
                const auto* cloud = new_config.option<ConfigOptionStrings>(key);
                if (preset_values.count(key) != 0 && local != nullptr && cloud != nullptr &&
                    PresetSyncUtils::has_lost_gcode(local->values, cloud->values)) {
                    repaired_config.set_key_value(key, cloud->clone());
                    repaired = true;
                    BOOST_LOG_TRIVIAL(info) << "SyncUserPresets repair lost G-code: " << name << ", key=" << key;
                }
            }
            if (!repaired) {
                unlock();
                return false;
            }
            new_config = std::move(repaired_config);
        }
        // Report configuration fields, which are misplaced into a wrong group.
        std::string incorrect_keys = Preset::remove_invalid_keys(new_config, default_preset.config);
        if (!incorrect_keys.empty()) {
            ++m_errors;
            BOOST_LOG_TRIVIAL(error) << "Error in a preset file: The preset \"" << name
                                     << "\" contains the following incorrect keys: " << incorrect_keys << ", which were removed";
        }
        if (need_update) {
            if (iter->name == m_edited_preset.name && iter->is_dirty) {
                // Keep modifies when update from remote
                new_config.apply_only(m_edited_preset.config, m_edited_preset.config.diff(iter->config));
                normalize_loaded_preset(new_config, m_type);
            }
            iter->config = new_config;
            iter->updated_time = cloud_update_time;
            iter->sync_info    = "save";
            iter->version      = cloud_version.value();
            iter->user_id = cloud_user_id;
            iter->setting_id = cloud_setting_id;
            iter->base_id = cloud_base_id;
            iter->filament_id = cloud_filament_id;
            //presets_loaded.emplace_back(*it->second);
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", update the user preset %1% from cloud, type %2%, setting_id %3%, base_id %4%, sync_info %5% inherits %6%, filament_id %7%")
               % iter->name %Preset::get_type_string(m_type) %iter->setting_id %iter->base_id %iter->sync_info %iter->inherits() % iter->filament_id;
        }
        else {
            //create a new one
            Preset preset(m_type, name, false);
            preset.is_system = false;
            preset.loaded = true;
            preset.config = new_config;
            preset.updated_time = cloud_update_time;
            preset.sync_info   = "save";
            preset.version      = cloud_version.value();
            preset.user_id = cloud_user_id;
            preset.setting_id = cloud_setting_id;
            preset.base_id = cloud_base_id;
            preset.filament_id = cloud_filament_id;

            size_t cur_index = iter - m_presets.begin();
            m_presets.insert(iter, preset);
            //m_presets.emplace_back (preset);
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", insert a new user preset %1%, type %2%, setting_id %3%, base_id %4%, sync_info %5% inherits %6%, filament_id %7%")
               %preset.name %Preset::get_type_string(m_type) %preset.setting_id %preset.base_id %preset.sync_info %preset.inherits() %preset.filament_id;
            if (cur_index <= m_idx_selected) {
                m_idx_selected ++;
                BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", increase m_idx_selected to %1%, due to user preset inserted")%m_idx_selected;
            }
        }
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
        errors_cummulative += "\n";
    }

    unlock();

    if (! errors_cummulative.empty())
        throw Slic3r::RuntimeError(errors_cummulative);

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, load user preset %1% , type %2%, errors_cummulative %3%")%name %Preset::get_type_string(m_type) %errors_cummulative;
    return (need_update)?false:true;
}

//re-sort and re-select
void PresetCollection::update_after_user_presets_loaded()
{
    lock();
    std::string     selected_name = get_selected_preset_name();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", before sort, type %1%, selected_idx %2%, selected_name %3%") %m_type %m_idx_selected %selected_name;
    std::sort(m_presets.begin() + m_num_default_presets, m_presets.end());
    this->select_preset_by_name(selected_name, false);
    unlock();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", after sort, type %1%, selected_idx %2%") %m_type %m_idx_selected;

    return;
}

//BBS: validate_preset
bool PresetCollection::validate_preset(const std::string &preset_name, std::string &inherit_name)
{
    std::deque<Preset>::iterator it       = this->find_preset_internal(preset_name);
    bool                         found    = (it != m_presets.end()) && (it->name == preset_name) && (it->is_system || it->is_default);
    if (!found) {
        it = this->find_preset_renamed(preset_name);
        found = it != m_presets.end() && (it->is_system || it->is_default);
    }
    if (!found) {
        if (!inherit_name.empty()) {
            it    = this->find_preset_internal(inherit_name);
            found = it != m_presets.end() && it->name == inherit_name && (it->is_system || it->is_default);
            if (found)
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": preset_name %1%, inherit_name %2%, found inherit in list")%preset_name %inherit_name;
            else
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": preset_name %1%, inherit_name %2%, can not found preset and inherit in list")%preset_name %inherit_name;
        }
        else {
            //inherit is null , should not happen , just consider it as valid
            found = false;
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": preset_name %1%, no inherit, set to not found")%preset_name;
        }
    }
    else {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": preset_name %1%, found in list")%preset_name;
    }

    return found;
}


void PresetCollection::migrate_user_preset_config(DynamicPrintConfig &config) const
{
    auto *inherits = config.option<ConfigOptionString>("inherits");
    if (inherits) {
        const std::string old_name = inherits->value;
        inherits->value = canonical_preset_name(old_name);
        const Preset *parent = find_preset(inherits->value, false);
        if (parent && is_legacy_k3_rename(old_name, *parent)) {
            validate_nozzle_parameter_inheritance(parent->config, config);
            DynamicPrintConfig merged(parent->config);
            merged.apply(config);
            const auto keys = config.keys();
            restore_legacy_k3_overrides(m_type, merged, config, parent->config,
                                        std::set<std::string>(keys.begin(), keys.end()));
            config = std::move(merged);
        }
    }
    if (m_owner)
        m_owner->migrate_preset_references(config);
}

// Load a preset from an already parsed config file, insert it into the sorted sequence of presets
// and select it, losing previous modifications.
Preset& PresetCollection::load_preset(const std::string &path, const std::string &name, const DynamicPrintConfig &config, bool select, Semver file_version, bool is_custom_defined)
{
    DynamicPrintConfig cfg(this->default_preset().config);
    auto keys = cfg.keys();
    prepare_type_nozzle_preset_defaults(cfg, config, m_type);
    if (has_nozzle_type_parameters(config))
        keys.erase(std::remove_if(keys.begin(), keys.end(),
            [&config](const std::string &key) { return !config.has(key); }), keys.end());
    cfg.apply_only(config, keys, true);
    return this->load_preset(path, name, std::move(cfg), select, file_version, is_custom_defined);
}

// Project presets must neither overwrite local connection settings nor
// create a duplicate printer solely because these settings differ.
static bool is_project_connection_key(const std::string &key)
{
    return key == "print_host" || key == "print_host_webui" || key == "printhost_apikey" ||
           key == "printhost_cafile" || key == "printhost_user" || key == "printhost_password" ||
           key == "printhost_port" || key == "printhost_authorization_type" || key == "printhost_ssl_ignore_revoke";
}

static bool profile_print_params_same(const DynamicPrintConfig &cfg_old, const DynamicPrintConfig &cfg_new)
{
    t_config_option_keys diff = cfg_old.diff(cfg_new);
    diff.erase(std::remove_if(diff.begin(), diff.end(), is_project_connection_key), diff.end());
    // Following keys are used by the UI, not by the slicing core, therefore they are not important
    // when comparing profiles for equality. Ignore them.
    for (const char *key : { "compatible_prints", "compatible_prints_condition",
                             "compatible_printers", "compatible_printers_condition", "inherits",
                             "print_settings_id", "filament_settings_id", "sla_print_settings_id", "sla_material_settings_id", "printer_settings_id",
                             "printer_model", "printer_variant", "default_print_profile", "default_filament_profile", "default_sla_print_profile", "default_sla_material_profile",
                             "mixed_filament_definitions", "mixed_filament_gradient_mode",
                             "mixed_filament_height_lower_bound", "mixed_filament_height_upper_bound",
                             "mixed_filament_advanced_dithering", "mixed_color_layer_height_a", "mixed_color_layer_height_b"
                             })
        diff.erase(std::remove(diff.begin(), diff.end(), key), diff.end());
    // Preset with the same name as stored inside the config exists.
    return diff.empty();
}

namespace {

struct ProjectVariantSchema
{
    const char *extruder_variant_key;
    const char *nozzle_variant_key;
    const char *extruder_id_key;
};

bool project_variant_schema(Preset::Type preset_type, ProjectVariantSchema &schema)
{
    switch (preset_type) {
    case Preset::TYPE_FILAMENT:
        schema = { "filament_extruder_variant", "filament_nozzle_variant", nullptr };
        return true;
    case Preset::TYPE_PRINT:
        schema = { "print_extruder_variant", "print_nozzle_variant", "print_extruder_id" };
        return true;
    case Preset::TYPE_PRINTER:
        schema = { "printer_extruder_variant", "printer_nozzle_variant", "printer_extruder_id" };
        return true;
    default:
        return false;
    }
}

size_t project_variant_option_stride(Preset::Type preset_type, const std::string &key,
                                     const ProjectVariantSchema &schema,
                                     const DynamicPrintConfig &source_config)
{
    if (key == schema.extruder_variant_key || key == schema.nozzle_variant_key ||
        (schema.extruder_id_key != nullptr && key == schema.extruder_id_key))
        return 0;

    if (preset_type == Preset::TYPE_FILAMENT)
        return filament_options_with_variant.count(key) == 0 ? 0 : 1;
    if (preset_type == Preset::TYPE_PRINT)
        return print_options_with_variant.count(key) == 0 ? 0 : 1;
    if (preset_type == Preset::TYPE_PRINTER) {
        if (printer_options_with_variant_2.count(key) != 0)
            return source_config.printer_motion_option_stride();
        if (printer_options_with_variant_1.count(key) != 0 ||
            key == "min_layer_height" || key == "max_layer_height")
            return 1;
    }
    return 0;
}

} // namespace

std::set<std::string> restore_project_variant_overrides(
    Preset::Type preset_type,
    DynamicPrintConfig &target_config,
    const DynamicPrintConfig &project_config,
    const DynamicPrintConfig &source_config,
    const std::set<std::string> &different_settings)
{
    std::set<std::string> handled_keys;
    ProjectVariantSchema schema{};
    if (!project_variant_schema(preset_type, schema))
        return handled_keys;

    const auto *source_extruder_variants =
        source_config.option<ConfigOptionStrings>(schema.extruder_variant_key);
    const auto *source_nozzle_variants =
        source_config.option<ConfigOptionInts>(schema.nozzle_variant_key);
    const auto *source_extruder_ids = schema.extruder_id_key == nullptr ? nullptr :
        source_config.option<ConfigOptionInts>(schema.extruder_id_key);
    if (source_extruder_variants == nullptr || source_extruder_variants->empty() ||
        source_nozzle_variants == nullptr ||
        source_nozzle_variants->size() != source_extruder_variants->size() ||
        (schema.extruder_id_key != nullptr &&
         (source_extruder_ids == nullptr || source_extruder_ids->size() != source_extruder_variants->size())))
        return handled_keys;

    std::vector<std::pair<std::string, size_t>> variant_keys;
    for (const std::string &key : different_settings) {
        const size_t stride = project_variant_option_stride(preset_type, key, schema, source_config);
        if (stride > 0)
            variant_keys.emplace_back(key, stride);
    }

    // Selector arrays describe the complete source table. The active project
    // selection is stored separately, so compact selector arrays must never be
    // copied over a complete preset table.
    for (const char *selector_key : { schema.extruder_variant_key, schema.nozzle_variant_key,
                                      schema.extruder_id_key }) {
        if (selector_key == nullptr || different_settings.count(selector_key) == 0)
            continue;
        handled_keys.emplace(selector_key);
        ConfigOption *target = target_config.option(selector_key);
        const ConfigOption *source = source_config.option(selector_key);
        if (target != nullptr && source != nullptr && target->type() == source->type())
            target->set(source);
    }

    if (variant_keys.empty())
        return handled_keys;

    const auto *project_extruder_variants =
        project_config.option<ConfigOptionStrings>(schema.extruder_variant_key);
    const auto *project_nozzle_variants =
        project_config.option<ConfigOptionInts>(schema.nozzle_variant_key);
    const auto *project_extruder_ids = schema.extruder_id_key == nullptr ? nullptr :
        project_config.option<ConfigOptionInts>(schema.extruder_id_key);
    const size_t project_rows = project_extruder_variants == nullptr ? 0 : project_extruder_variants->size();
    const size_t source_rows = source_extruder_variants->size();

    // Legacy single-nozzle profiles use separate presets for each diameter.
    // Their saved UI nozzle index is not an identity in a diameter-specific
    // parameter table. Only relax that index for an unambiguous single row;
    // physical extruder and flow identities must still match.
    const auto *project_diameters = project_config.option<ConfigOptionFloats>("nozzle_diameter");
    const auto *project_nozzle_ids = project_config.option<ConfigOptionStrings>("nozzle_variant_ids");
    const bool legacy_single_row = project_rows == 1 && source_rows == 1 &&
        project_diameters != nullptr && project_diameters->size() == 1 &&
        (project_nozzle_ids == nullptr || project_nozzle_ids->empty());

    std::string selector_error;
    if (project_rows == 0 || project_nozzle_variants == nullptr ||
        project_nozzle_variants->size() != project_rows ||
        (schema.extruder_id_key != nullptr &&
         (project_extruder_ids == nullptr || project_extruder_ids->size() != project_rows))) {
        selector_error = "invalid compact selector arrays";
    }

    std::vector<size_t> source_row_for_project(project_rows, source_rows);
    if (selector_error.empty()) {
        for (size_t project_row = 0; project_row < project_rows; ++project_row) {
            size_t matched_row = source_rows;
            for (size_t source_row = 0; source_row < source_rows; ++source_row) {
                if (source_extruder_variants->values[source_row] != project_extruder_variants->values[project_row] ||
                    (!legacy_single_row &&
                     source_nozzle_variants->values[source_row] != project_nozzle_variants->values[project_row]) ||
                    (schema.extruder_id_key != nullptr &&
                     source_extruder_ids->values[source_row] != project_extruder_ids->values[project_row]))
                    continue;
                if (matched_row != source_rows) {
                    selector_error = "compact row matches multiple source rows";
                    break;
                }
                matched_row = source_row;
            }
            if (!selector_error.empty())
                break;
            if (matched_row == source_rows) {
                selector_error = "compact row has no matching source row";
                break;
            }
            if (std::find(source_row_for_project.begin(), source_row_for_project.begin() + project_row,
                          matched_row) != source_row_for_project.begin() + project_row) {
                selector_error = "multiple compact rows match the same source row";
                break;
            }
            source_row_for_project[project_row] = matched_row;
        }
    }

    auto fallback_to_source = [&](const std::string &key, const std::string &reason,
                                  size_t stride, size_t project_size, size_t source_size) {
        ConfigOption *target = target_config.option(key);
        const ConfigOption *project = project_config.option(key);
        const ConfigOption *source = source_config.option(key);
        auto serialized = [](const ConfigOption *option) {
            return option == nullptr ? std::string("<missing>") : option->serialize();
        };
        if (target != nullptr && source != nullptr && target->type() == source->type())
            target->set(source);
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__
            << ": unable to restore compact variant option"
            << ", preset_type=" << Preset::get_type_string(preset_type)
            << ", key=" << key
            << ", reason=" << reason
            << ", project_rows=" << project_rows
            << ", source_rows=" << source_rows
            << ", stride=" << stride
            << ", project_size=" << project_size
            << ", source_size=" << source_size
            << ", project_values=" << serialized(project)
            << ", source_values=" << serialized(source)
            << ", project_extruder_variants=" << serialized(project_extruder_variants)
            << ", project_nozzle_variants=" << serialized(project_nozzle_variants)
            << ", project_extruder_ids=" << serialized(project_extruder_ids)
            << ", source_extruder_variants=" << serialized(source_extruder_variants)
            << ", source_nozzle_variants=" << serialized(source_nozzle_variants)
            << ", source_extruder_ids=" << serialized(source_extruder_ids)
            << ", fallback=source preset";
    };

    for (const auto &[key, stride] : variant_keys) {
        handled_keys.emplace(key);
        const ConfigOption *project_option = project_config.option(key);
        const ConfigOption *source_option = source_config.option(key);
        ConfigOption *target_option = target_config.option(key);
        const auto *project_vector = dynamic_cast<const ConfigOptionVectorBase *>(project_option);
        const auto *source_vector = dynamic_cast<const ConfigOptionVectorBase *>(source_option);
        auto *target_vector = dynamic_cast<ConfigOptionVectorBase *>(target_option);
        const size_t project_size = project_vector == nullptr ? 0 : project_vector->size();
        const size_t source_size = source_vector == nullptr ? 0 : source_vector->size();

        if (!selector_error.empty()) {
            fallback_to_source(key, selector_error, stride, project_size, source_size);
            continue;
        }
        if (project_vector == nullptr || source_vector == nullptr || target_vector == nullptr ||
            project_option->type() != source_option->type() || target_option->type() != source_option->type()) {
            fallback_to_source(key, "incompatible option type", stride, project_size, source_size);
            continue;
        }
        if (project_size != project_rows * stride) {
            fallback_to_source(key, "compact option size does not match selector rows", stride,
                               project_size, source_size);
            continue;
        }
        if (source_size == 0 || (source_size > stride && source_size != source_rows * stride)) {
            fallback_to_source(key, "source option size does not match selector rows", stride,
                               project_size, source_size);
            continue;
        }

        std::unique_ptr<ConfigOption> merged(source_option->clone());
        auto *merged_vector = static_cast<ConfigOptionVectorBase *>(merged.get());
        merged_vector->resize(source_rows * stride, source_option);
        for (size_t source_row = 0; source_row < source_rows; ++source_row) {
            for (size_t offset = 0; offset < stride; ++offset) {
                const size_t source_index = source_size == source_rows * stride ?
                    source_row * stride + offset : std::min(offset, source_size - 1);
                merged_vector->set_at(source_option, source_row * stride + offset, source_index);
            }
        }
        for (size_t project_row = 0; project_row < project_rows; ++project_row) {
            const size_t target_row = source_row_for_project[project_row];
            for (size_t offset = 0; offset < stride; ++offset)
                merged_vector->set_at(project_option, target_row * stride + offset,
                                      project_row * stride + offset);
        }
        target_option->set(merged.get());
    }

    return handled_keys;
}

// Centralized historical identities; no per-profile JSON metadata is required.
static std::vector<std::string> legacy_k3_preset_names(const Preset &source)
{
    if (!source.is_system || source.vendor == nullptr || source.vendor->id != "Creality")
        return {};
    const std::string model = "Creality K3";
    if (source.type == Preset::TYPE_PRINTER) {
        if (source.name != model)
            return {};
    } else if (source.type == Preset::TYPE_PRINT || source.type == Preset::TYPE_FILAMENT) {
        if (!boost::algorithm::ends_with(source.name, " @" + model))
            return {};
    } else {
        return {};
    }
    const std::string prefix = source.name.substr(0, source.name.size() - model.size());
    return {prefix + "Creality F039 0.4 nozzle", prefix + "Creality F039",
            prefix + "Creality K3 0.4 nozzle"};
}

static bool is_legacy_k3_rename(const std::string &old_name, const Preset &source)
{
    const auto names = legacy_k3_preset_names(source);
    return std::find(names.begin(), names.end(), old_name) != names.end();
}

static void restore_legacy_k3_overrides(Preset::Type type, DynamicPrintConfig &target,
    const DynamicPrintConfig &project, const DynamicPrintConfig &source,
    const std::set<std::string> &different_settings)
{
    ProjectVariantSchema schema{};
    if (!project_variant_schema(type, schema))
        return;
    const auto *project_variants = project.option<ConfigOptionStrings>(schema.extruder_variant_key);
    const auto *project_nozzles = project.option<ConfigOptionInts>(schema.nozzle_variant_key);
    if ((project_variants && (project_variants->size() > 1 ||
         std::any_of(project_variants->values.begin(), project_variants->values.end(),
                     [](const std::string &value) { return value != "Direct Drive Standard"; }))) ||
        (project_nozzles && std::any_of(project_nozzles->values.begin(), project_nozzles->values.end(),
                                      [](int value) { return value != 0; }))) {
        restore_project_variant_overrides(type, target, project, source, different_settings);
        return;
    }
    const auto *variants = source.option<ConfigOptionStrings>(schema.extruder_variant_key);
    const auto *nozzles = source.option<ConfigOptionInts>(schema.nozzle_variant_key);
    const auto *extruders = schema.extruder_id_key ? source.option<ConfigOptionInts>(schema.extruder_id_key) : nullptr;
    if (!variants || !nozzles || variants->size() != nozzles->size() ||
        (schema.extruder_id_key && (!extruders || extruders->size() != variants->size())))
        return;

    // These explicit old profile names describe four 0.4 mm Standard nozzles.
    // Old process scalars apply to all four; old printer arrays retain E1-E4 order.
    // A split filament preset contains one material's 0.4 mm values.
    std::vector<size_t> rows;
    for (size_t i = 0; i < variants->size(); ++i)
        if (variants->values[i] == "Direct Drive Standard" && nozzles->values[i] == 0)
            rows.push_back(i);
    const size_t expected_rows = type == Preset::TYPE_FILAMENT ? 1 : 4;
    if (rows.size() != expected_rows)
        return;
    if (extruders)
        for (size_t i = 0; i < rows.size(); ++i)
            if (extruders->values[rows[i]] != int(i + 1))
                return;

    DynamicPrintConfig compact(project);
    auto keys = different_settings;
    for (const char *key : {schema.extruder_variant_key, schema.nozzle_variant_key, schema.extruder_id_key}) {
        if (!key)
            continue;
        const auto *option = source.option(key);
        std::unique_ptr<ConfigOption> selector(option->clone());
        auto *vector = static_cast<ConfigOptionVectorBase *>(selector.get());
        vector->resize(rows.size());
        for (size_t i = 0; i < rows.size(); ++i)
            vector->set_at(option, i, rows[i]);
        compact.set_key_value(key, selector.release());
        keys.insert(key);
    }
    for (const std::string &key : different_settings) {
        const size_t stride = project_variant_option_stride(type, key, schema, source);
        auto *option = dynamic_cast<ConfigOptionVectorBase *>(compact.option(key));
        if (stride == 0 || !option || option->empty() || option->size() == rows.size() * stride)
            continue;
        if (option->size() == 1 || option->size() == stride) {
            std::unique_ptr<ConfigOption> original(option->clone());
            const size_t count = option->size();
            option->resize(rows.size() * stride);
            for (size_t i = 0; i < option->size(); ++i)
                option->set_at(original.get(), i, i % count);
        }
    }
    restore_project_variant_overrides(type, target, compact, source, keys);
}

// Load a preset from an already parsed config file, insert it into the sorted sequence of presets
// and select it, losing previous modifications.
// Only a single profile could be edited at at the same time, which introduces complexity when loading
// filament profiles for multi-extruder printers.
std::pair<Preset*, bool> PresetCollection::load_external_preset(
    // Path to the profile source file (a G-code, an AMF or 3MF file, a config file)
    const std::string           &path,
    // Name of the profile, derived from the source file name.
    const std::string           &name,
    // Original name of the profile, extracted from the loaded config. Empty, if the name has not been stored.
    const std::string           &original_name,
    // Config to initialize the preset from. It may contain configs of all presets merged in a single dictionary!
    const DynamicPrintConfig    &combined_config,
    //different settings list
    const std::set<std::string> &different_settings_list,
    // Select the preset after loading?
    LoadAndSelect                select,
    const Semver                file_version,
    const std::string           filament_id)
{
    if (has_nozzle_type_parameters(combined_config))
        throw ConfigurationError("Invalid nozzle parameter schema: type-based project preset restoration is not enabled yet");
    if (m_type == Preset::TYPE_FILAMENT)
        validate_filament_constraint_cardinality(combined_config, 1);
    // Load the preset over a default preset, so that the missing fields are filled in from the default preset.
    DynamicPrintConfig cfg(this->default_preset_for(combined_config).config);
    // SoftFever: ignore print connection info from project
    auto        keys = cfg.keys();
    keys.erase(std::remove_if(keys.begin(), keys.end(), is_project_connection_key), keys.end());
    cfg.apply_only(combined_config, keys, true);
    std::string                 &inherits = Preset::inherits(cfg);
    const std::string original_inherits = inherits;
    inherits = this->canonical_preset_name(inherits);

    //BBS: add different settings check logic, replace the old system preset's default value with new system preset's default values
    std::deque<Preset>::iterator it       = this->find_preset_internal(original_name);
    bool                         found    = it != m_presets.end() && it->name == original_name;
    if (! found) {
        // Try to match the original_name against the "renamed_from" profile names of loaded system profiles.
        it = this->find_preset_renamed(original_name);
        found = it != m_presets.end();
    }

    if (found && it->is_system && it->name != original_name) {
        if (m_type == Preset::TYPE_PRINTER)
            cfg.opt_string("printer_settings_id", true) = it->name;
        else if (m_type == Preset::TYPE_PRINT)
            cfg.opt_string("print_settings_id", true) = it->name;
        else if (m_type == Preset::TYPE_FILAMENT)
            cfg.option<ConfigOptionStrings>("filament_settings_id", true)->values = {it->name};
    }

    const bool from_project = boost::algorithm::iends_with(name, ".3mf") ||
                              boost::algorithm::iends_with(name, ".cxprj");
    // Known system names (including explicit rename aliases) keep their normal migration.
    // A separately named user printer is an identity even if its parameters equal its parent.
    const bool preserve_printer_name = from_project && m_type == Preset::TYPE_PRINTER &&
        !original_name.empty() &&
        (found ? !it->is_system && !it->is_default :
                 original_name != original_inherits && original_name != inherits);

    // Keep a coherent compact snapshot before non-dirty options are refreshed
    // from the current complete system preset.
    DynamicPrintConfig project_variant_config(cfg);
    // Keep printer topology in the snapshot only. Filament configs have already
    // been split out of the project; their printer was loaded before them.
    const DynamicPrintConfig *project_printer_config = &combined_config;
    if (!combined_config.has("nozzle_diameter") && m_type == Preset::TYPE_FILAMENT && m_owner != nullptr)
        project_printer_config = &m_owner->printers.get_edited_preset().config;
    project_variant_config.apply_only(*project_printer_config,
                                     {"nozzle_diameter", "nozzle_variant_ids"}, true);

    // New projects store complete tables in the main configuration. Keep every
    // saved row, including inactive specifications; compact restoration below is
    // only for the existing older project reader.
    const bool complete_project_table = from_project && PresetBundle::has_project_filament_table(combined_config);
    if (complete_project_table && m_type == Preset::TYPE_FILAMENT)
        validate_filament_variant_table(cfg);
    if (!complete_project_table && !inherits.empty() && (different_settings_list.size() > 0)) {
        auto iter = this->find_preset_internal(inherits);
        if (iter != m_presets.end() && iter->name == inherits) {
            require_same_nozzle_parameter_schema(project_variant_config, iter->config);
            if (is_legacy_k3_rename(original_inherits, *iter))
                restore_legacy_k3_overrides(m_type, cfg, project_variant_config, iter->config, different_settings_list);
            else
                restore_project_variant_overrides(
                    m_type, cfg, project_variant_config, iter->config, different_settings_list);
            //std::vector<std::string> dirty_options = cfg.diff(iter->config);
            for (auto &opt : keys) {
                if (different_settings_list.find(opt) != different_settings_list.end())
                    continue;
                ConfigOption *opt_src = iter->config.option(opt);
                ConfigOption *opt_dst = cfg.option(opt);
                if (opt_src && opt_dst && (*opt_src != *opt_dst)) {
                    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" change key %1% from old_value %2% to inherit's value %3%, preset_name %4%, inherits_name %5%")
                            %opt %(opt_dst->serialize()) %(opt_src->serialize()) %original_name %inherits;
                    opt_dst->set(opt_src);
                }
            }
        }
    }
    else if (!complete_project_table && found && it->is_system && (different_settings_list.size() > 0)) {
        require_same_nozzle_parameter_schema(project_variant_config, it->config);
        if (is_legacy_k3_rename(original_name, *it))
            restore_legacy_k3_overrides(m_type, cfg, project_variant_config, it->config, different_settings_list);
        else
            restore_project_variant_overrides(
                m_type, cfg, project_variant_config, it->config, different_settings_list);
        for (auto &opt : keys) {
            if (different_settings_list.find(opt) != different_settings_list.end())
                continue;
            ConfigOption *opt_src = it->config.option(opt);
            ConfigOption *opt_dst = cfg.option(opt);
            if (opt_src && opt_dst && (*opt_src != *opt_dst)) {
                BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" change key %1% from old_value %2% to new_value %3%, preset_name %4%")
                        %opt %(opt_dst->serialize()) %(opt_src->serialize()) %original_name;
                opt_dst->set(opt_src);
            }
        }
    }

    if (m_type == Preset::TYPE_FILAMENT) {
        // These fields describe the saved filament itself. Explicit zero/empty
        // values must survive the refresh of non-dirty system settings above.
        // Missing fields inherit only from a resolved preset, then use defaults.
        const Preset *source = inherits.empty() ? nullptr : this->find_preset(inherits, false, true);
        if (source == nullptr && found)
            source = &*it;
        for (const std::string &key : filament_constraint_keys()) {
            const ConfigOption *value = combined_config.option(key);
            if (value == nullptr && source != nullptr)
                value = source->config.option(key);
            if (value == nullptr)
                value = this->default_preset_for(combined_config).config.option(key);
            if (value != nullptr)
                cfg.set_key_value(key, value->clone());
        }
        validate_filament_constraint_cardinality(cfg, 1);
    }

    normalize_loaded_preset(cfg, m_type);

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, type %1% , path %2%, name %3%, original_name %4%, inherits %5%")%Preset::get_type_string(m_type) %path %name %original_name %inherits;
    // Slots load back to front. A slot which inherited its original preset
    // must not acquire a different slot's edits when the latter is selected.
    const Preset *rule_source = found ? &*it :
        (inherits.empty() ? nullptr : this->find_preset(inherits, false, true));
    const bool referenced = from_project && m_type == Preset::TYPE_FILAMENT && rule_source && m_owner &&
        m_owner->filament_presets.size() > 1 && std::find(m_owner->filament_presets.begin(),
            m_owner->filament_presets.end(), rule_source->name) != m_owner->filament_presets.end();
    const bool preserve_filament_source = referenced || (m_type == Preset::TYPE_FILAMENT && rule_source != nullptr &&
        std::any_of(filament_constraint_keys().begin(), filament_constraint_keys().end(),
            [&cfg, rule_source](const std::string &key) {
                const ConfigOption *source = rule_source->config.option(key);
                const ConfigOption *target = cfg.option(key);
                if (source == nullptr)
                    source = FullPrintConfig::defaults().option(key);
                return source != nullptr && target != nullptr && *source != *target;
            }));
    if (select == LoadAndSelect::Never) {
        // Some filament profile has been selected and modified already.
        // Check whether this profile is equal to the modified edited profile.
        const Preset &edited = this->get_edited_preset();
        if (!preserve_filament_source && (edited.name == original_name || edited.name == inherits) && profile_print_params_same(edited.config, cfg)) {
            // Just point to that already selected and edited profile.
            //BBS: add config related logs
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" Just point to that already selected and edited profile %1%")%edited.name;
            return std::make_pair(&(*this->find_preset_internal(edited.name)), false);
        }
    }
    // Is there a preset already loaded with the name stored inside the config?
    /*std::deque<Preset>::iterator it       = this->find_preset_internal(original_name);
    bool                         found    = it != m_presets.end() && it->name == original_name;
    if (! found) {
        // Try to match the original_name against the "renamed_from" profile names of loaded system profiles.
        it = this->find_preset_renamed(original_name);
        found = it != m_presets.end();
    }*/
    if (found && profile_print_params_same(it->config, cfg)) {
        // The preset exists and it matches the values stored inside config.
        if (select == LoadAndSelect::Always)
            this->select_preset(it - m_presets.begin());
        //BBS: set the preset to visible
        if ( !it->is_visible ) {
            it->is_visible = true;
            //AppConfig* app_config = get_app_config();
            //if (app_config)
            //    app_config->set(AppConfig::SECTION_FILAMENTS, it->name, "1");
        }
        //BBS: add config related logs
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" The preset exists and it matches the values stored inside config. using original_name %1%")%original_name;
        return std::make_pair(&(*it), false);
    }
    // For a selected local printer, apply project differences to the edited
    // copy below. Never overwrite a stored preset or a referenced filament.
    if (found && (preserve_filament_source || (preserve_printer_name && select != LoadAndSelect::Always))) {
        if (referenced && inherits.empty() && it->is_system)
            inherits = it->name;
        found = false;
        it = m_presets.end();
    }
    if (!found && !preserve_printer_name && !preserve_filament_source && select != LoadAndSelect::Never && !inherits.empty()) {
        // Try to use a system profile as a base to select the system profile
        // and override its settings with the loaded ones.
        assert(it == m_presets.end());
        it    = this->find_preset_internal(inherits);
        found = it != m_presets.end() && it->name == inherits;
        if (found && profile_print_params_same(it->config, cfg)) {
            // The system preset exists and it matches the values stored inside config.
            if (select == LoadAndSelect::Always)
                this->select_preset(it - m_presets.begin());
            //BBS: set the preset to visible
            if ( !it->is_visible ) {
                it->is_visible = true;
                //AppConfig* app_config = get_app_config();
                //if (app_config)
                //    app_config->set(AppConfig::SECTION_FILAMENTS, it->name, "1");
            }
            //BBS: add config related logs
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" The preset exists and it matches the values stored inside config. using inherits %1%")%inherits;
            return std::make_pair(&(*it), false);
        }
    }
    if (found) {
        //BBS: only select preset for always
        //if (select != LoadAndSelect::Never) {
        if (select == LoadAndSelect::Always) {
            // Select the existing preset and override it with new values, so that
            // the differences will be shown in the preset editor against the referenced profile.
            this->select_preset(it - m_presets.begin());
            // The source config may contain keys from many possible preset types. Just copy those that relate to this preset.
            //this->get_edited_preset().config.apply_only(combined_config, keys, true);
            this->get_edited_preset().config.apply_only(cfg, keys, true);
            this->update_dirty();
            update_saved_preset_from_current_preset();
            assert(this->get_edited_preset().is_dirty);
            //BBS: set the preset to visible
            if ( !it->is_visible ) {
                it->is_visible = true;
                //AppConfig* app_config = get_app_config();
                //if (app_config)
                //    app_config->set(AppConfig::SECTION_FILAMENTS, it->name, "1");
            }
            //BBS: add config related logs
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" Select the existing preset %1% and override it with new values")%it->name;
            return std::make_pair(&(*it), this->get_edited_preset().is_dirty);
        }

        //BBS: for other filaments under AMS
        if (it->is_project_embedded) {
            //update the properties back to the preset
            it->config.apply_only(cfg, keys, true);
            it->is_dirty = false;

            return std::make_pair(&(*it), false);
        }
        if (inherits.empty()) {
            // Update the "inherits" field.
            // There is a profile with the same name already loaded. Should we update the "inherits" field?
            inherits = it->vendor ? it->name : it->inherits();
        }
    }

    // The external preset does not match an internal preset, load the external preset.
    std::string new_name;
    //BBS: add project embedded preset logic
    //BBS: refine the name logic
    for (size_t idx = 0;; ++ idx) {
        std::string prefix;
        if (original_name.empty()) {
            if (!inherits.empty()) {
                if (idx == 0)
                    prefix = inherits;
                else
                    prefix = inherits + "-" + std::to_string(idx);
            }
            else {
                if (idx > 0)
                    prefix =  std::to_string(idx);
            }
        } else {
            std::string reduced_name = original_name;
            //TODO
            //boost::regex rx("3mf\(*\)");
            //boost::iterator_range<std::string::iterator> result = boost::algorithm::find_regex(reduced_name, rx);
            //if (!result.empty()) {
            //    reduced_name = std::string(result.begin(), result.end());
            //}

            if (idx == 0)
                prefix = reduced_name;
            else
                prefix = reduced_name + "-" + std::to_string(idx) ;
        }
        //new_name = name + suffix;
        if (preserve_printer_name)
            new_name = idx == 0 ? original_name : original_name + " (" + name + ")" +
                (idx == 1 ? std::string() : "-" + std::to_string(idx));
        else
            new_name = prefix + "(" + name + ")";
        it = this->find_preset_internal(new_name);
        if (it == m_presets.end() || it->name != new_name)
            // Unique profile name. Insert a new profile.
            break;
        if (profile_print_params_same(it->config, cfg)) {
            // The preset exists and it matches the values stored inside config.
            if (select == LoadAndSelect::Always)
                this->select_preset(it - m_presets.begin());
            //BBS: add config related logs
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" The preset %1% exists and it matches the values stored inside config.")%new_name;
            return std::make_pair(&(*it), false);
        }
        // Form another profile name.
    }
    // Insert a new profile.
    //BBS: add project embedded preset logic
    if (m_type == Preset::TYPE_PRINT)
        cfg.option<ConfigOptionString >("print_settings_id", true)->value  = new_name;
    else if (m_type == Preset::TYPE_FILAMENT)
        cfg.option<ConfigOptionStrings>("filament_settings_id", true)->values[0] = new_name;
    else if (m_type == Preset::TYPE_PRINTER)
        cfg.option<ConfigOptionString>("printer_settings_id", true)->value = new_name;
    Preset &preset = this->load_preset(path, new_name, std::move(cfg), select == LoadAndSelect::Always);
    preset.is_external = true;
    preset.version = file_version;
    if (!filament_id.empty())
        preset.filament_id = filament_id;
    else {
        if (!inherits.empty()) {
            Preset *parent = this->find_preset(inherits, false, true);
            if (parent)
                preset.filament_id = parent->filament_id;
        }
    }
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << preset.name << " filament_id: " << preset.filament_id << " base_id: " << preset.base_id;
    if (from_project) {
        preset.is_project_embedded = true;
         this->get_edited_preset().is_project_embedded = true;
    }
    else {
        //external config
        preset.file = path_for_preset(preset);
        //BBS: save full config here for external
        //we can not reach here
        preset.save(nullptr);
    }
    if (&this->get_selected_preset() == &preset)
        this->get_edited_preset().is_external = true;

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", type %1% added a preset, name %2%, path %3%, is_system %4%, is_default %5% is_external %6%")%Preset::get_type_string(m_type) %preset.name %preset.file %preset.is_system %preset.is_default %preset.is_external;
    return std::make_pair(&preset, false);
}

Preset& PresetCollection::load_preset(const std::string &path, const std::string &name, DynamicPrintConfig &&config, bool select, Semver file_version, bool is_custom_defined)
{
    normalize_loaded_preset(config, m_type);
    if (m_type == Preset::TYPE_FILAMENT)
        validate_filament_constraint_cardinality(config, 1);
    lock();
    auto it = this->find_preset_internal(name);
    if (it == m_presets.end() || it->name != name) {
        // The preset was not found. Create a new preset.
        if (m_presets.begin() + m_idx_selected >= it)
            ++m_idx_selected;
        it = m_presets.emplace(it, Preset(m_type, name, false));
    }
    Preset &preset = *it;
    preset.file = path;
    preset.config = std::move(config);
    preset.loaded = true;
    preset.is_dirty = false;
    preset.custom_defined = is_custom_defined ? "1": "0";
    //BBS
    if (file_version.valid())
        preset.version = file_version;
    if (select)
        this->select_preset_by_name(name, true);
    unlock();
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", preset type %1%, name %2%, path %3%, is_system %4%, is_default %5% is_visible %6%")%Preset::get_type_string(m_type) %preset.name %preset.file %preset.is_system %preset.is_default %preset.is_visible;
    return preset;
}

bool PresetCollection::clone_presets(std::vector<Preset const *> const &presets, std::vector<std::string> &failures, std::function<void(Preset &, Preset::Type &)> modifier, bool force_rewritten)
{
    std::vector<Preset> new_presets;
    for (auto curr_preset : presets) {
        new_presets.push_back(*curr_preset);
        auto &preset = new_presets.back();
        preset.vendor         = nullptr;
        preset.renamed_from.clear();
        preset.setting_id.clear();
        preset.inherits().clear();
        preset.is_default  = false;
        preset.is_system   = false;
        preset.is_external = false;
        preset.is_visible = true;
        preset.is_project_embedded = false;
        modifier(preset, m_type);
        if (find_preset(preset.name) && !force_rewritten) {
            failures.push_back(preset.name);
        }
        if (m_type == Preset::TYPE_PRINT)
            preset.config.option<ConfigOptionString>("print_settings_id", true)->value = preset.name;
        else if (m_type == Preset::TYPE_FILAMENT)
            preset.config.option<ConfigOptionStrings>("filament_settings_id", true)->values[0] = preset.name;
        else if (m_type == Preset::TYPE_PRINTER)
            preset.config.option<ConfigOptionString>("printer_settings_id", true)->value = preset.name;
    }
    if (!failures.empty() && !force_rewritten)
        return false;
    lock();
    auto old_name = this->get_edited_preset().name;
    for (auto preset : new_presets) {
        preset.alias.clear();
        set_custom_preset_alias(preset);
        preset.base_id.clear();
        preset.file = this->path_for_preset(preset);
        auto it = this->find_preset_internal(preset.name);
        assert((it == m_presets.end() || it->name != preset.name) || force_rewritten);
        if (it == m_presets.end() || it->name != preset.name) {
            Preset &new_preset = *m_presets.insert(it, preset);
            new_preset.save(nullptr);
        } else if (force_rewritten) {
            *it = preset;
            (*it).save(nullptr);
        }
    }
    this->select_preset_by_name(old_name, true);
    unlock();
    return true;
}

bool PresetCollection::clone_presets_for_printer(std::vector<Preset const *> const &     templates,
                                                 std::vector<std::string> &              failures,
                                                 std::string const &                     printer,
                                                 std::function<std::string(std::string)> create_filament_id,
                                                 bool                                    force_rewritten)
{
    return clone_presets(templates, failures, [printer, create_filament_id](Preset &preset, Preset::Type &type) {
            std::string prefix          = preset.name.substr(0, preset.name.find(" @"));
            std::replace(prefix.begin(), prefix.end(), '/', '-');
            preset.name                 = prefix + " @" + printer;
            auto *compatible_printers   = dynamic_cast<ConfigOptionStrings *>(preset.config.option("compatible_printers"));
            compatible_printers->values = std::vector<std::string>{printer};
            preset.is_visible           = true;
            if (type == Preset::TYPE_FILAMENT) {
                preset.filament_id = create_filament_id(prefix);
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << preset.name << " create filament_id: " << preset.filament_id;
            }
    }, force_rewritten);
}

bool PresetCollection::clone_presets_for_filament(Preset const *const &     preset,
                                                  std::vector<std::string> &failures,
                                                  std::string const &       filament_name,
                                                  std::string const &       filament_id,
                                                  const DynamicConfig &     dynamic_config,
                                                  const std::string &       compatible_printers,
                                                  bool                      force_rewritten)
{
    std::vector<Preset const *> const presets = {preset};
    return clone_presets(presets, failures, [&filament_name, &filament_id, &dynamic_config, &compatible_printers](Preset &preset, Preset::Type &type) {
        preset.name        = filament_name + " @" + compatible_printers;
        if (type == Preset::TYPE_FILAMENT) {
            preset.config.apply_only(dynamic_config, {"filament_vendor", "compatible_printers", "filament_type"},true);

            preset.filament_id = filament_id;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << preset.name << " is cloned and filament_id: " << filament_id;
         }
        },
        force_rewritten);
}

std::map<std::string, std::vector<Preset const *>> PresetCollection::get_filament_presets() const
{
    std::map<std::string, std::vector<Preset const *>> filament_presets;
    for (auto &preset : m_presets) {
        if (preset.is_user()) {
            if (preset.inherits() == "") { filament_presets[preset.filament_id].push_back(&preset); }
            continue;
        }
        if (get_preset_base(preset) == &preset) { filament_presets[preset.filament_id].push_back(&preset); }
    }
    return filament_presets;
}

//Creality: get preset vendor
std::string PresetCollection::findInheritsVendor(const std::string& name)
{
    Preset* p = find_preset(name);
    if (!p)
        return "Custom";

    if (p->vendor)
        return p->vendor->name;

    const ConfigOptionVectorBase* vec = static_cast<const ConfigOptionVectorBase*>(p->config.option("filament_vendor"));
    if (!vec) {
        auto inherits = p->inherits();
        if (!inherits.empty())
            return findInheritsVendor(inherits);
        else
            return "Custom";
    }

    if (vec->is_vector()) {
        auto vendors = vec->vserialize();
        if (vendors.empty())
            return "Custom";
        else
            return vendors[0];
    } else
        return vec->serialize();
}

std::string PresetCollection::getVendor(const Preset& preset)
{        
        if (preset.vendor)
            return preset.vendor->name;

        const ConfigOptionVectorBase* vec = static_cast<const ConfigOptionVectorBase*>(preset.config.option("filament_vendor"));
        if (!vec) {
            auto inherits = preset.inherits();
            if (!inherits.empty())
                return findInheritsVendor(inherits);
            else
                return "Custom";
        }

        if (vec->is_vector()) 
        {
            auto vendors = vec->vserialize();
            if (vendors.empty())
                return "Custom";
            else
                return vendors[0];
        } else
            return vec->serialize();
}

//BBS: add project embedded preset logic
void PresetCollection::save_current_preset(const std::string &new_name, bool detach, bool save_to_project, Preset* _curr_preset)
{
    Preset curr_preset = _curr_preset ? *_curr_preset : m_edited_preset;
    if (_curr_preset && m_type == Preset::TYPE_PRINT && !detach && !save_to_project && curr_preset.is_user() &&
        new_name != curr_preset.name)
        adapt_related_k3_process(m_owner, curr_preset.config, curr_preset.base_id);
    // Stamp only a copy saved from the printer editor. A mode toggle must never dirty the system preset.
    if (!_curr_preset && m_owner && m_type == Preset::TYPE_PRINTER && new_name != curr_preset.name &&
        nozzle_preset_capabilities(curr_preset.config).supports_multi_diameter()) {
        const bool multi = multi_nozzle_diameter_mode_enabled(m_owner->project_config);
        curr_preset.config.option<ConfigOptionString>("printer_nozzle_diameter_mode", true)->value = multi ? "multi" : "single";
    }
    //BBS: add lock logic for sync preset in background
    std::string final_inherits;
    Preset*    target_preset = nullptr;
    lock();
    // 1) Find the preset with a new_name or create a new one,
    // initialize it with the edited config.
    auto it = this->find_preset_internal(new_name);
    if (it != m_presets.end() && it->name == new_name) {
        // Preset with the same name found.
        Preset &preset = *it;
        //BBS: add project embedded preset logic
        if (preset.is_default || preset.is_system) {
        //if (preset.is_default || preset.is_external || preset.is_system)
            // Cannot overwrite the default preset.
            //BBS: add lock logic for sync preset in background
            unlock();
            return;
        }
        // Overwriting an existing preset.
        std::string inherits = preset.inherits();
        target_preset = &preset;
        preset.config = std::move(curr_preset.config);
        preset.config.set("inherits", inherits);
        // The newly saved preset will be activated -> make it visible.
        preset.is_visible = true;
        //TODO: remove the detach logic
        if (detach) {
            // Clear the link to the parent profile.
            preset.vendor = nullptr;
			preset.inherits().clear();
			preset.alias.clear();
			preset.renamed_from.clear();
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": save preset %1% , with detach")%new_name;
        }
        //BBS: add lock logic for sync preset in background

        if (m_type == Preset::TYPE_PRINT)
            preset.config.option<ConfigOptionString>("print_settings_id", true)->value = new_name;
        else if (m_type == Preset::TYPE_FILAMENT)
            preset.config.option<ConfigOptionStrings>("filament_settings_id", true)->values[0] = new_name;
        else if (m_type == Preset::TYPE_PRINTER)
            preset.config.option<ConfigOptionString>("printer_settings_id", true)->value = new_name;
        final_inherits = preset.inherits();
        // TODO: apply change from custom root to devided presets.
        if (preset.inherits().empty()) {
            for (auto &preset2 : m_presets)
                if (preset2.inherits() == preset.name)
                    preset2.reload(preset);
        }
    } else {
        // Creating a new preset.
        Preset       &preset   = *m_presets.insert(it, curr_preset);
        target_preset          = &preset;
        std::string  &inherits = preset.inherits();
        std::string   old_name = preset.name;
        preset.name = new_name;
        preset.vendor = nullptr;
		preset.alias.clear();
        preset.renamed_from.clear();
        preset.setting_id.clear();
        if (detach) {
        	// Clear the link to the parent profile.
        	inherits.clear();
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": save preset %1% , with detach")%new_name;
        } else if (is_base_preset(preset)) {
            if(old_name != new_name) {
                // The preset is a base profile. Update the "renamed_from" field.
                inherits = old_name;
            }
            
        }
        preset.is_default  = false;
        preset.is_system   = false;
        preset.is_external = false;
        preset.file        = this->path_for_preset(preset);
        // The newly saved preset will be activated -> make it visible.
        preset.is_visible  = true;
        // Just system presets have aliases
        preset.alias.clear();
        //BBS: add project embedded preset logic
        if (save_to_project) {
            preset.is_project_embedded = true;
        }
        else
            preset.is_project_embedded = false;
        if (m_type == Preset::TYPE_PRINT)
            preset.config.option<ConfigOptionString>("print_settings_id", true)->value = new_name;
        else if (m_type == Preset::TYPE_FILAMENT)
            preset.config.option<ConfigOptionStrings>("filament_settings_id", true)->values[0] = new_name;
        else if (m_type == Preset::TYPE_PRINTER)
            preset.config.option<ConfigOptionString>("printer_settings_id", true)->value = new_name;
        // add printer_select_mac field when a system printer preset is saved as a user/project preset
        if (m_type == Preset::TYPE_PRINTER && curr_preset.is_system) {
            const std::string selected_mac = get_preset_bound_device_mac(curr_preset);
            if (!selected_mac.empty())
                preset.config.set_key_value("printer_select_mac", new ConfigOptionString(selected_mac));
        }

        //BBS: add lock logic for sync preset in background
        final_inherits = inherits;
    }
    // 2) Finalize and store the target preset before activating it. Activation copies
    // the selected preset into the edited and saved snapshots, so all identity fields
    // have to be complete at that point.
    assert(target_preset != nullptr);
    Preset* parent_preset = nullptr;
    if (!final_inherits.empty()) {
        parent_preset = this->find_preset(final_inherits, false, true);
        if (parent_preset && target_preset->base_id.empty()) {
            target_preset->base_id = parent_preset->setting_id;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " base_id: " << parent_preset->setting_id;
        }
    }
    if (detach)
        target_preset->base_id.clear();

    if (parent_preset)
        target_preset->save(&(parent_preset->config));
    else
        target_preset->save(nullptr);

    // 3) Activate only after the canonical preset has its final identity.
    this->select_preset_by_name(new_name, true);
    unlock();
}

bool PresetCollection::delete_current_preset()
{
    Preset &selected = this->get_selected_preset();
    if (selected.is_default)
        return false;

    if (get_preset_base(selected) == &selected) {
        for (auto &preset2 : m_presets)
            if (preset2.inherits() == selected.name)
                return false;
    }

    //BBS: add project embedded preset logic and refine is_external
    //if (! selected.is_external && ! selected.is_system) {
    if (! selected.is_system) {
        //BBS Erase the preset file.
        selected.remove_files();
    }
    //BBS: add lock logic for sync preset in background
    lock();
    // Remove the preset from the list.
    m_presets.erase(m_presets.begin() + m_idx_selected);
    unlock();

    // Find the next visible preset.
    size_t new_selected_idx = m_idx_selected;
    if (new_selected_idx < m_presets.size())
        for (; new_selected_idx < m_presets.size() && ! m_presets[new_selected_idx].is_visible; ++ new_selected_idx) ;
    if (new_selected_idx == m_presets.size())
        for (--new_selected_idx; new_selected_idx > 0 && !m_presets[new_selected_idx].is_visible; --new_selected_idx);
    this->select_preset(new_selected_idx);
    return true;
}

bool PresetCollection::delete_preset(const std::string& name)
{
    auto it = this->find_preset_internal(name);

    Preset& preset = *it;
    if (preset.is_default)
        return false;
    //BBS: add project embedded preset logic and refine is_external
    //if (!preset.is_external && !preset.is_system) {
    if (! preset.is_system) {
        preset.remove_files();
    }
    //BBS: add lock logic for sync preset in background
    lock();
    m_presets.erase(it);
    unlock();

    return true;
}

const Preset* PresetCollection::get_selected_preset_parent() const
{
    if (this->get_selected_idx() == size_t(-1))
        // This preset collection has no preset activated yet. Only the get_edited_preset() is valid.
        return nullptr;

    const Preset 	  &selected_preset = this->get_selected_preset();
    if (get_preset_base(selected_preset) == &selected_preset)
        return &selected_preset;

    const Preset 	  &edited_preset   = this->get_edited_preset();
    const std::string &inherits        = edited_preset.inherits();
    const Preset      *preset          = nullptr;
    if (inherits.empty()) {
        if (selected_preset.is_external)
            return nullptr;
        preset = &this->default_preset(m_type == Preset::Type::TYPE_PRINTER && edited_preset.printer_technology() == ptSLA ? 1 : 0);
    } else
        preset = this->find_preset(inherits, false);
    if (preset == nullptr) {
	    // Resolve the "renamed_from" field.
    	assert(! inherits.empty());
    	auto it = this->find_preset_renamed(inherits);
		if (it != m_presets.end())
			preset = &(*it);
    }
    //BBS: add project embedded preset logic and refine is_external
    return (preset == nullptr/* || preset->is_default || preset->is_external*/) ? nullptr : preset;
    //return (preset == nullptr/* || preset->is_default*/ || preset->is_external) ? nullptr : preset;
}

const Preset* PresetCollection::get_preset_parent(const Preset& child) const
{
    const std::string &inherits = child.inherits();
    if (inherits.empty())
// 		return this->get_selected_preset().is_system ? &this->get_selected_preset() : nullptr;
        return nullptr;
    const Preset* preset = this->find_preset(inherits, false);
    if (preset == nullptr) {
    	auto it = this->find_preset_renamed(inherits);
		if (it != m_presets.end())
			preset = &(*it);
    }
    return
         // not found
        (preset == nullptr/* || preset->is_default */||
         // this should not happen, user profile should not derive from an external profile
         //BBS: add project embedded preset logic and refine is_external
         /*preset->is_external ||*/
         // this should not happen, however people are creative, see GH #4996
         preset == &child) ?
            nullptr :
            preset;
}

const Preset *PresetCollection::get_preset_base(const Preset &child) const
{
    if (child.is_system || child.is_default)
        return &child;
    // Handle user preset
    if (child.inherits().empty())
        return &child; // this is user root
    auto inherits = find_preset(child.inherits());
    return inherits ? get_preset_base(*inherits) : nullptr;
}

// Return vendor of the first parent profile, for which the vendor is defined, or null if such profile does not exist.
PresetWithVendorProfile PresetCollection::get_preset_with_vendor_profile(const Preset &preset) const
{
	const Preset		*p = &preset;
	const VendorProfile *v = nullptr;
	do {
		if (p->vendor != nullptr) {
			v = p->vendor;
			break;
		}
		p = this->get_preset_parent(*p);
	} while (p != nullptr);
	return PresetWithVendorProfile(preset, v);
}

const std::string& PresetCollection::get_preset_name_by_alias(const std::string& alias) const
{
	for (
		// Find the 1st profile name with the alias.
		auto it = Slic3r::lower_bound_by_predicate(m_map_alias_to_profile_name.begin(), m_map_alias_to_profile_name.end(), [&alias](auto &l){ return l.first < alias; });
		// Continue over all profile names with the same alias.
		it != m_map_alias_to_profile_name.end() && it->first == alias; ++ it)
        for (const std::string &preset_name : it->second) {
            if (auto it_preset = this->find_preset_internal(preset_name);
			it_preset != m_presets.end() && it_preset->name == preset_name &&
            it_preset->is_visible && (it_preset->is_compatible || size_t(it_preset - m_presets.begin()) == m_idx_selected))
	        return it_preset->name;
        }
		
    return alias;
}

const std::string* PresetCollection::get_preset_name_renamed(const std::string &old_name) const
{
	auto it_renamed = m_map_system_profile_renamed.find(old_name);
	if (it_renamed != m_map_system_profile_renamed.end())
		return &it_renamed->second;
	return nullptr;
}

bool PresetCollection::is_alias_exist(const std::string &alias, Preset* preset)
{
    auto it = m_map_alias_to_profile_name.find(alias);
    if (m_map_alias_to_profile_name.end() == it) return false;
    if (!preset) return true;

    auto compatible_printers = dynamic_cast<ConfigOptionStrings *>(preset->config.option("compatible_printers"));
    if (compatible_printers == nullptr) return true;

    for (const std::string &printer_name : compatible_printers->values) {
        auto printer_iter = m_printer_hold_alias.find(printer_name);
        if (m_printer_hold_alias.end() != printer_iter) {
            auto alias_iter = m_printer_hold_alias[printer_name].find(alias);
            if (m_printer_hold_alias[printer_name].end() != alias_iter) {
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << " The alias already exists: " << alias << " and the preset name: " << preset->name;
                return true;
            }
        }
    }
    return false;
}

const std::string& PresetCollection::get_suffix_modified() {
    return g_suffix_modified;
}

// Return a preset by its name. If the preset is active, a temporary copy is returned.
// If a preset is not found by its name, null is returned.
Preset* PresetCollection::find_preset(const std::string &name, bool first_visible_if_not_found, bool real)
{
    Preset key(m_type, name, false);
    auto it = this->find_preset_internal(name);
    // Ensure that a temporary copy is returned if the preset found is currently selected.
    return (it != m_presets.end() && it->name == key.name) ? &this->preset(it - m_presets.begin(), real) :
        first_visible_if_not_found ? &this->first_visible() : nullptr;
}
std::string PresetCollection::canonical_preset_name(const std::string &name) const
{
    if (name.empty() || this->find_preset(name, false) != nullptr)
        return name;
    const auto it = this->find_preset_renamed(name);
    return it != m_presets.end() && it->is_system ? it->name : name;
}

Preset* PresetCollection::find_preset_by_id(const std::string& settings_id)
{
    auto it = this->find_preset_internal_by_id(settings_id);
    if (it != m_presets.end())
        return &this->preset(it - m_presets.begin(), true);
    return nullptr;
}

// Return index of the first visible preset. Certainly at least the '- default -' preset shall be visible.
size_t PresetCollection::first_visible_idx() const
{
    //BBS: set first visible filament to fla
    size_t first_visible = -1;
    size_t idx = m_default_suppressed ? m_num_default_presets : 0;
    for (; idx < m_presets.size(); ++ idx)
        if (m_presets[idx].is_visible) {
            if (first_visible == -1)
                first_visible = idx;
            if (m_type != Preset::TYPE_FILAMENT)
                break;
            else {
                if (m_presets[idx].name.find("PLA") != std::string::npos) {
                    first_visible = idx;
                    break;
                }
            }
        }
    if (first_visible == -1)
        first_visible = 0;
    return first_visible;
}

void PresetCollection::set_default_suppressed(bool default_suppressed)
{
    if (m_default_suppressed != default_suppressed) {
        m_default_suppressed = default_suppressed;
        bool default_visible = ! default_suppressed || m_idx_selected < m_num_default_presets;
        for (size_t i = 0; i < m_num_default_presets; ++ i)
            m_presets[i].is_visible = default_visible;
    }
}

size_t PresetCollection::update_compatible_internal(const PresetWithVendorProfile &active_printer, const PresetWithVendorProfile *active_print, PresetSelectCompatibleType unselect_if_incompatible,
                                                  const std::vector<std::string> &extra_compatible_printers)
{
    DynamicPrintConfig config;
    config.set_key_value("printer_preset", new ConfigOptionString(active_printer.preset.name));
    const auto *diameters = dynamic_cast<const ConfigOptionFloats *>(active_printer.preset.config.option("nozzle_diameter"));
    if (diameters != nullptr)
        config.set_key_value("num_extruders", new ConfigOptionInt(int(diameters->size())));
    const bool active_printer_typed = has_nozzle_type_parameters(active_printer.preset.config);
    struct ResolvedExtraPrinter {
        std::string name;
        const Preset *preset = nullptr;
    };
    std::vector<ResolvedExtraPrinter> resolved_extra_printers;
    bool all_extra_valid_and_typed = true;
    if (active_printer_typed && m_owner != nullptr && m_type == Preset::TYPE_FILAMENT && !extra_compatible_printers.empty()) {
        resolved_extra_printers.reserve(extra_compatible_printers.size());
        for (const std::string &name : extra_compatible_printers) {
            const Preset *candidate = m_owner->printers.find_preset(name, false);
            if (candidate == nullptr || !has_nozzle_type_parameters(candidate->config))
                all_extra_valid_and_typed = false;
            resolved_extra_printers.push_back({name, candidate});
        }
    }
    bool some_compatible = false;
    for (size_t idx_preset = m_num_default_presets; idx_preset < m_presets.size(); ++ idx_preset) {
        bool    selected        = idx_preset == m_idx_selected;
        Preset &preset_selected = m_presets[idx_preset];
        Preset &preset_edited   = selected ? m_edited_preset : preset_selected;

        bool    was_compatible  = preset_edited.is_compatible;
        preset_edited.compatibility_error.clear();
        if (active_printer_typed) {
            PresetCompatibilityResult result = m_owner == nullptr
                ? PresetCompatibilityResult{PresetCompatibilityStatus::InvalidConfiguration, "Missing preset bundle for type-based compatibility"}
                : m_owner->evaluate_preset_compatibility(preset_edited, active_printer.preset,
                    active_print == nullptr ? nullptr : &active_print->preset);
            // A user filament may be explicitly linked to another installed K3 diameter.
            const bool can_skip_extra = all_extra_valid_and_typed && !preset_edited.is_user() &&
                !has_nozzle_type_parameters(preset_edited.config);
            if (result.status == PresetCompatibilityStatus::Incompatible && m_type == Preset::TYPE_FILAMENT &&
                !resolved_extra_printers.empty() && !can_skip_extra) {
                for (const ResolvedExtraPrinter &extra : resolved_extra_printers) {
                    if (extra.preset == nullptr) {
                        result = {PresetCompatibilityStatus::InvalidConfiguration, "Missing compatible printer preset: " + extra.name};
                        break;
                    }
                    result = m_owner->evaluate_preset_compatibility(preset_edited, *extra.preset,
                        active_print == nullptr ? nullptr : &active_print->preset);
                    if (result.status != PresetCompatibilityStatus::Incompatible)
                        break;
                }
            }
            preset_edited.is_compatible = result.is_compatible();
            if (result.status == PresetCompatibilityStatus::InvalidConfiguration)
                preset_edited.compatibility_error = std::move(result.diagnostic);
        } else {
            const PresetWithVendorProfile this_preset_with_vendor_profile = this->get_preset_with_vendor_profile(preset_edited);
            preset_edited.is_compatible = is_compatible_with_printer(this_preset_with_vendor_profile, active_printer, &config);
            if (active_print != nullptr)
                preset_edited.is_compatible &= is_compatible_with_print(this_preset_with_vendor_profile, *active_print, active_printer);
        }
        some_compatible |= preset_edited.is_compatible;
        if (!preset_edited.is_compatible && preset_edited.compatibility_error.empty() && selected &&
        	(unselect_if_incompatible == PresetSelectCompatibleType::Always || (unselect_if_incompatible == PresetSelectCompatibleType::OnlyIfWasCompatible && was_compatible)))
            m_idx_selected = size_t(-1);
        if (selected) {
            preset_selected.is_compatible = preset_edited.is_compatible;
            preset_selected.compatibility_error = preset_edited.compatibility_error;
        }
    }
    // Update visibility of the default profiles here if the defaults are suppressed, the current profile is not compatible and we don't want to select another compatible profile.
    if (m_idx_selected >= m_num_default_presets && m_default_suppressed)
	    for (size_t i = 0; i < m_num_default_presets; ++ i)
	        m_presets[i].is_visible = ! some_compatible;
    return m_idx_selected;
}

// Update a dirty flag of the current preset
// Return true if the dirty flag changed.
bool PresetCollection::update_dirty()
{
    bool was_dirty = this->get_selected_preset().is_dirty;
    bool is_dirty  = current_is_dirty();
    this->get_selected_preset().is_dirty = is_dirty;
    this->get_edited_preset().is_dirty = is_dirty;

    return was_dirty != is_dirty;
}

template<class T>
void add_correct_opts_to_diff(const std::string &opt_key, t_config_option_keys& vec, const ConfigBase &other, const ConfigBase &this_c)
{
    const T* opt_init = static_cast<const T*>(other.option(opt_key));
    const T* opt_cur = static_cast<const T*>(this_c.option(opt_key));
    int opt_init_max_id = opt_init->values.size() - 1;
    if (opt_init_max_id < 0) {
        for (int i = 0; i < int(opt_cur->values.size()); i++)
            vec.emplace_back(opt_key + "#" + std::to_string(i));
        return;
    }

    for (int i = 0; i < int(opt_cur->values.size()); i++)
    {
        int init_id = i <= opt_init_max_id ? i : 0;
        if (opt_cur->values[i] != opt_init->values[init_id])
            vec.emplace_back(opt_key + "#" + std::to_string(i));
    }
}

// Use deep_diff to correct return of changed options, considering individual options for each extruder.
inline t_config_option_keys deep_diff(const ConfigBase &config_this, const ConfigBase &config_other)
{
    t_config_option_keys diff;
    for (const t_config_option_key &opt_key : config_this.keys()) {
        const ConfigOption *this_opt  = config_this.option(opt_key);
        const ConfigOption *other_opt = config_other.option(opt_key);
        if (this_opt != nullptr && other_opt != nullptr && *this_opt != *other_opt)
        {
            //BBS: add bed_exclude_area
            if (opt_key == "printable_area" || opt_key == "bed_exclude_area" || opt_key == "compatible_prints" || opt_key == "compatible_printers" || opt_key == "thumbnails") {
                // Scalar variable, or a vector variable, which is independent from number of extruders,
                // thus the vector is presented to the user as a single input.
                diff.emplace_back(opt_key);
            } else if (opt_key == "default_filament_profile") {
                // Ignore this field, it is not presented to the user, therefore showing a "modified" flag for this parameter does not help.
                // Also the length of this field may differ, which may lead to a crash if the block below is used.
            }
            else if (opt_key == "thumbnails") {
                // "thumbnails" can not contain extensions in old config but they are valid and use PNG extension by default
                // So, check if "thumbnails" is really changed
                // We will compare full thumbnails instead of exactly config values
                auto [thumbnails, er]         = GCodeThumbnails::make_and_check_thumbnail_list(config_this);
                auto [thumbnails_new, er_new] = GCodeThumbnails::make_and_check_thumbnail_list(config_other);
                if (thumbnails != thumbnails_new || er != er_new)
                    // if those strings are actually the same, erase them from the list of dirty oprions
                    diff.emplace_back(opt_key);
            } else {
                switch (other_opt->type()) {
                case coInts:    add_correct_opts_to_diff<ConfigOptionInts       >(opt_key, diff, config_other, config_this);  break;
                case coBools:   add_correct_opts_to_diff<ConfigOptionBools      >(opt_key, diff, config_other, config_this);  break;
                case coFloats:  add_correct_opts_to_diff<ConfigOptionFloats     >(opt_key, diff, config_other, config_this);  break;
                case coStrings: add_correct_opts_to_diff<ConfigOptionStrings    >(opt_key, diff, config_other, config_this);  break;
                case coPercents:add_correct_opts_to_diff<ConfigOptionPercents   >(opt_key, diff, config_other, config_this);  break;
                case coPoints:  add_correct_opts_to_diff<ConfigOptionPoints     >(opt_key, diff, config_other, config_this);  break;
                // BBS
                case coEnums:   add_correct_opts_to_diff<ConfigOptionInts       >(opt_key, diff, config_other, config_this);  break;
                default:        diff.emplace_back(opt_key);     break;
                }
            }
        }
    }
    return diff;
}

static constexpr const std::initializer_list<const char*> optional_keys { "compatible_prints", "compatible_printers" };
//BBS: skip these keys for dirty check
static std::set<std::string> skipped_in_dirty = {"printer_settings_id", "print_settings_id", "filament_settings_id", "inherits", "curr_bed_type","belt_Z_offset", "mixed_filament_definitions",
    "mixed_filament_gradient_mode", "mixed_filament_height_lower_bound", "mixed_filament_height_upper_bound",
    "mixed_filament_advanced_dithering", "mixed_color_layer_height_a", "mixed_color_layer_height_b"};


static void normalize_shared_nozzle_dirty_options(
    std::vector<std::string> &changed, const Preset &edited, const Preset &reference,
    const DynamicPrintConfig *printer_config, bool deep_compare)
{
    const NozzleParameterTable table = edited.type == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
        edited.type == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
    const DynamicPrintConfig *reference_printer = edited.type == Preset::TYPE_PRINTER ? &reference.config : printer_config;
    const DynamicPrintConfig *edited_printer = edited.type == Preset::TYPE_PRINTER ? &edited.config : printer_config;
    if (reference_printer == nullptr || edited_printer == nullptr)
        return;
    const NozzleParameterComparison comparison(reference.config, *reference_printer, edited.config, *edited_printer, table);
    if (!comparison.valid())
        return; // Keep raw differences for invalid tables.
    const auto base_key = [](const std::string &key) { return key.substr(0, key.find('#')); };
    const auto is_selector = [&](const std::string &key) {
        const std::string base = base_key(key);
        return table == NozzleParameterTable::Printer ?
            base == "printer_nozzle_types" :
            table == NozzleParameterTable::Process ? is_process_variant_selector(base) : is_filament_variant_selector(base);
    };
    const bool selectors_changed = std::any_of(changed.begin(), changed.end(), is_selector);
    changed.erase(std::remove_if(changed.begin(), changed.end(), is_selector), changed.end());
    for (const std::string &key : edited.config.keys()) {
        if (nozzle_parameter_option_stride(edited.config, table, key) == 0)
            continue;
        std::vector<PresetVariantOptionDiff> differences;
        const bool compared = comparison.compare(key, differences);
        const auto matches = [&](const std::string &candidate) { return base_key(candidate) == key; };
        if (!compared) {
            if (selectors_changed && std::none_of(changed.begin(), changed.end(), matches))
                changed.push_back(key);
            continue;
        }
        changed.erase(std::remove_if(changed.begin(), changed.end(), matches), changed.end());
        if (!differences.empty()) {
            if (deep_compare)
                for (const auto &difference : differences)
                    changed.push_back(key + "#" + std::to_string(difference.edited_index));
            else
                changed.push_back(key);
        }
    }
}

static void normalize_preset_variant_dirty_options(
    std::vector<std::string> &changed,
    const Preset *edited,
    const Preset *reference,
    const DynamicPrintConfig *printer_config,
    bool deep_compare)
{
    if (edited != nullptr && reference != nullptr && edited->type == reference->type &&
        (edited->type == Preset::TYPE_PRINTER || edited->type == Preset::TYPE_PRINT || edited->type == Preset::TYPE_FILAMENT) &&
        (has_nozzle_type_parameters(edited->config) || has_nozzle_type_parameters(reference->config))) {
        if (has_nozzle_type_parameters(edited->config) &&
            has_nozzle_type_parameters(reference->config) == has_nozzle_type_parameters(edited->config))
            normalize_shared_nozzle_dirty_options(changed, *edited, *reference, printer_config, deep_compare);
        return;
    }
    if (edited == nullptr || reference == nullptr || edited->type != reference->type ||
        (edited->type != Preset::TYPE_PRINT && edited->type != Preset::TYPE_FILAMENT))
        return;

    const bool is_process = edited->type == Preset::TYPE_PRINT;
    const std::set<std::string> &variant_options = is_process ?
        print_options_with_variant : filament_options_with_variant;
    const auto is_selector = [is_process](const std::string &key) {
        return is_process ? is_process_variant_selector(key) : is_filament_variant_selector(key);
    };

    const bool selectors_changed = std::any_of(changed.begin(), changed.end(),
        is_selector);

    // Selector arrays describe row ownership. They are not independently
    // editable values, but a selector change may alter the effective mapping
    // of a multi-row option, so all affected options are checked below.
    changed.erase(std::remove_if(changed.begin(), changed.end(),
        is_selector), changed.end());

    for (const std::string &key : variant_options) {
        if (is_selector(key))
            continue;

        auto changed_it = std::find(changed.begin(), changed.end(), key);
        if (changed_it == changed.end() && !selectors_changed)
            continue;

        std::vector<PresetVariantOptionDiff> differences;
        const bool compared = is_process ?
            compare_process_variant_option_by_identity(
                reference->config, edited->config, key, differences) :
            compare_filament_variant_option_by_identity(
                reference->config, edited->config, key, differences);
        if (compared) {
            if (differences.empty()) {
                changed.erase(std::remove(changed.begin(), changed.end(), key), changed.end());
            } else if (changed_it == changed.end()) {
                // Raw vectors may be equal while changed selectors assign
                // their values to different preset-variant identities.
                changed.emplace_back(key);
            }
            continue;
        }

        // Keep malformed or non-alignable multi-row options dirty when the
        // selectors changed. Scalar common defaults are selector-independent.
        if (selectors_changed && changed_it == changed.end()) {
            const auto *reference_option = dynamic_cast<const ConfigOptionVectorBase *>(
                reference->config.option(key));
            const auto *edited_option = dynamic_cast<const ConfigOptionVectorBase *>(
                edited->config.option(key));
            if (reference_option != nullptr && edited_option != nullptr &&
                (reference_option->size() > 1 || edited_option->size() > 1))
                changed.emplace_back(key);
        }
    }
}

static void remove_skipped_dirty_options(std::vector<std::string> &changed)
{
    changed.erase(std::remove_if(changed.begin(), changed.end(), [](const std::string &key) {
        return skipped_in_dirty.count(key) != 0;
    }), changed.end());
}
const Preset &PresetCollection::current_dirty_reference(std::optional<Preset> &storage) const
{
    const Preset &selected = get_selected_preset();
    const auto &edited = get_edited_preset().config;
    if (m_owner == nullptr || type() != Preset::TYPE_PRINTER || !has_nozzle_type_parameters(edited))
        return selected;

    const auto *installed = edited.option<ConfigOptionFloats>("nozzle_diameter");
    const auto *original = selected.config.option<ConfigOptionFloats>("nozzle_diameter");
    const auto flows = [](const DynamicPrintConfig &config) {
        const auto *value = config.option("nozzle_volume_type");
        return dynamic_cast<const ConfigOptionVector<int> *>(value ? value : config.option("default_nozzle_volume_type"));
    };
    const auto *installed_flows = flows(edited);
    const auto *original_flows = flows(selected.config);
    if (!installed || !original || installed->size() != original->size() || !installed_flows || !original_flows ||
        installed_flows->empty() || original_flows->empty() ||
        (*installed == *original && *installed_flows == *original_flows))
        return selected;

    // Project the saved preset onto this installation. Retain its custom limits
    // at unchanged positions and use the shipped limits for each replaced nozzle.
    const auto *min = selected.config.option<ConfigOptionFloats>("min_layer_height");
    const auto *max = selected.config.option<ConfigOptionFloats>("max_layer_height");
    if (!min || min->empty() || !max || max->empty())
        return selected;
    std::vector<double> minimums, maximums;
    for (size_t i = 0; i < installed->size(); ++i) {
        double minimum = min->get_at(i), maximum = max->get_at(i);
        if (installed->get_at(i) != original->get_at(i) || installed_flows->get_at(i) != original_flows->get_at(i)) {
            try {
                const auto choices = m_owner->get_nozzle_variants(i);
                const auto nozzle = std::find_if(choices.begin(), choices.end(), [&](const NozzleVariantInfo &item) {
                    return item.is_default;
                });
                if (nozzle == choices.end())
                    return selected;
                minimum = nozzle->min_layer_height;
                maximum = nozzle->max_layer_height;
            } catch (const ConfigurationError &) {
                return selected;
            }
        }
        minimums.push_back(minimum);
        maximums.push_back(maximum);
    }

    auto &reference = storage.emplace(selected).config;
    reference.set_key_value("nozzle_diameter", installed->clone());
    if (const auto *flow = edited.option("nozzle_volume_type"))
        reference.set_key_value("nozzle_volume_type", flow->clone());
    reference.option<ConfigOptionFloats>("min_layer_height")->values = std::move(minimums);
    reference.option<ConfigOptionFloats>("max_layer_height")->values = std::move(maximums);
    return *storage;
}

bool PresetCollection::is_dirty(const Preset *edited, const Preset *reference) const
{
    if (edited != nullptr && reference != nullptr) {
        if (!reference->config.equals(edited->config, &skipped_in_dirty)) {
            std::vector<std::string> changed = reference->config.diff(edited->config);
            remove_skipped_dirty_options(changed);
            normalize_preset_variant_dirty_options(changed, edited, reference,
                m_owner == nullptr ? nullptr : &m_owner->printers.get_edited_preset().config, false);
            if (!changed.empty())
                return true;
        }
        // The "compatible_printers" option key is handled differently from the others:
        // It is not mandatory. If the key is missing, it means it is compatible with any printer.
        // If the key exists and it is empty, it means it is compatible with no printer.
        for (auto &opt_key : optional_keys)
            if (reference->config.has(opt_key) != edited->config.has(opt_key))
                return true;
    }
    return false;
}

std::vector<std::string> PresetCollection::dirty_options(const Preset *edited, const Preset *reference, const bool deep_compare /*= false*/) const
{
    std::vector<std::string> changed;
    if (edited != nullptr && reference != nullptr) {
        // Only compares options existing in both configs.
        changed = deep_compare ?
                deep_diff(edited->config, reference->config) :
                reference->config.diff(edited->config);
        normalize_preset_variant_dirty_options(changed, edited, reference,
                m_owner == nullptr ? nullptr : &m_owner->printers.get_edited_preset().config, deep_compare);
        // The "compatible_printers" option key is handled differently from the others:
        // It is not mandatory. If the key is missing, it means it is compatible with any printer.
        // If the key exists and it is empty, it means it is compatible with no printer.
        for (auto &opt_key : optional_keys)
            if (reference->config.has(opt_key) != edited->config.has(opt_key))
                changed.emplace_back(opt_key);
    }
    return changed;
}

//BBS: add function for dirty_options_without_option_list
std::vector<std::string> PresetCollection::dirty_options_without_option_list(const Preset *edited, const Preset *reference, const std::set<std::string>& option_ignore_list, const bool deep_compare) const
{
    std::vector<std::string> changed;
    if (edited != nullptr && reference != nullptr) {
        // Only compares options existing in both configs.
        changed = deep_compare ?
                deep_diff(edited->config, reference->config) :
                reference->config.diff(edited->config);
        normalize_preset_variant_dirty_options(changed, edited, reference,
                m_owner == nullptr ? nullptr : &m_owner->printers.get_edited_preset().config, deep_compare);
        // The "compatible_printers" option key is handled differently from the others:
        // It is not mandatory. If the key is missing, it means it is compatible with any printer.
        // If the key exists and it is empty, it means it is compatible with no printer.
        for (auto &opt_key : optional_keys) {
            if (reference->config.has(opt_key) != edited->config.has(opt_key))
                changed.emplace_back(opt_key);
        }
        auto iter = changed.begin();
        while (iter != changed.end()) {
            if (option_ignore_list.find(*iter) != option_ignore_list.end()) {
                iter = changed.erase(iter);
            }
            else {
                ++iter;
            }
        }
    }
    return changed;
}

// Select a new preset. This resets all the edits done to the currently selected preset.
// If the preset with index idx does not exist, a first visible preset is selected.
Preset& PresetCollection::select_preset(size_t idx)
{
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": %1% try to select preset %2%")%Preset::get_type_string(m_type) %idx;
    for (Preset &preset : m_presets)
        preset.is_dirty = false;
    if (idx >= m_presets.size())
        idx = first_visible_idx();
    m_idx_selected = idx;
    m_edited_preset = m_presets[idx];
    if (m_type == Preset::TYPE_PRINTER && m_owner != nullptr)
        m_owner->m_is_belt_preset = m_edited_preset.config.opt_bool("machine_is_belt");
    update_saved_preset_from_current_preset();
    bool default_visible = ! m_default_suppressed || m_idx_selected < m_num_default_presets;
    for (size_t i = 0; i < m_num_default_presets; ++i)
        m_presets[i].is_visible = default_visible;
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": %1% select success, m_idx_selected %2%, name %3%, is_system %4%, is_default %5%")%Preset::get_type_string(m_type) % m_idx_selected % m_edited_preset.name % m_edited_preset.is_system % m_edited_preset.is_default;
    return m_presets[idx];
}

bool PresetCollection::select_preset_by_name(const std::string &name_w_suffix, bool force)
{
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": %1%, try to select by name %2%, force %3%")%Preset::get_type_string(m_type) %name_w_suffix %force;
    std::string name = Preset::remove_suffix_modified(name_w_suffix);
    // 1) Try to find the preset by its name.
    auto it = this->find_preset_internal(name);
    size_t idx = 0;
    if (it != m_presets.end() && it->name == name && it->is_visible)
        // Preset found by its name and it is visible.
        idx = it - m_presets.begin();
    else {
        // Find the first visible preset.
        for (size_t i = m_default_suppressed ? m_num_default_presets : 0; i < m_presets.size(); ++ i)
            if (m_presets[i].is_visible) {
                idx = i;
                break;
            }
        // If the first visible preset was not found, return the 0th element, which is the default preset.
    }

    // 2) Select the new preset.
    if (m_idx_selected != idx || force) {
        this->select_preset(idx);
        //BBS: add config related logs
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": %1%, select %2%, success")%Preset::get_type_string(m_type) %name_w_suffix;
        return true;
    }

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": %1%, select %2%, failed")%Preset::get_type_string(m_type) %name_w_suffix;
    return false;
}

bool PresetCollection::select_preset_by_name_strict(const std::string &name)
{
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": %1%, try to select by name %2%")%Preset::get_type_string(m_type) %name;
    // 1) Try to find the preset by its name.
    auto it = this->find_preset_internal(name);

    size_t idx = (size_t)-1;
    if (it != m_presets.end() && it->name == name && it->is_visible)
        // Preset found by its name.
        idx = it - m_presets.begin();
    // 2) Select the new preset.
    if (idx != (size_t)-1) {
        this->select_preset(idx);
        //BBS: add config related logs
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": %1%, select %2%, success")%Preset::get_type_string(m_type) %name;
        return true;
    }
    m_idx_selected = idx;
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": %1%, select %2%, failed")%Preset::get_type_string(m_type) %name;
    return false;
}

// Merge one vendor's presets with the other vendor's presets, report duplicates.
std::vector<std::string> PresetCollection::merge_presets(PresetCollection &&other, const VendorMap &new_vendors)
{
    std::vector<std::string> duplicates;
    for (Preset &preset : other.m_presets) {
        if (preset.is_default || preset.is_external)
            continue;
        Preset key(m_type, preset.name);
        auto it = std::lower_bound(m_presets.begin() + m_num_default_presets, m_presets.end(), key);
        if (it == m_presets.end() || it->name != preset.name) {
            if (preset.vendor != nullptr) {
                // Re-assign a pointer to the vendor structure in the new PresetBundle.
                auto it = new_vendors.find(preset.vendor->id);
                assert(it != new_vendors.end());
                preset.vendor = &it->second;
            }
            m_presets.emplace(it, std::move(preset));
        } else
            duplicates.emplace_back(std::move(preset.name));
    }
    return duplicates;
}

void PresetCollection::update_vendor_ptrs_after_copy(const VendorMap &new_vendors)
{
    const auto update_vendor_ptr = [&new_vendors](Preset &preset) {
        if (preset.vendor != nullptr) {
            assert(!preset.is_default && !preset.is_external);
            auto it = new_vendors.find(preset.vendor->id);
            assert(it != new_vendors.end());
            preset.vendor = it == new_vendors.end() ? nullptr : &it->second;
        }
    };
    for (Preset &preset : m_presets)
        update_vendor_ptr(preset);
    // Both snapshots own a Preset copy and must not retain the source bundle's vendor.
    update_vendor_ptr(m_edited_preset);
    update_vendor_ptr(m_saved_preset);
}

void PresetCollection::update_map_alias_to_profile_name()
{
	m_map_alias_to_profile_name.clear();
    for (const Preset &preset : m_presets) {
        m_map_alias_to_profile_name[preset.alias].push_back(preset.name);
    }
	// now m_map_alias_to_profile_name is map, not need sort
	//std::sort(m_map_alias_to_profile_name.begin(), m_map_alias_to_profile_name.end(), [](auto &l, auto &r) { return l.first < r.first; });
}

// Cloud packages carry the current process names. Keep historical UI names usable
// for saved selections and user presets regardless of where the catalog was loaded.
static std::vector<std::string> system_preset_previous_names(const Preset &preset)
{
    auto names = legacy_k3_preset_names(preset);
    if (preset.is_system && preset.type == Preset::TYPE_PRINT && preset.vendor && preset.vendor->id == "Creality") {
        static const std::map<std::string, std::string> previous_process_names = {
            {"0.08mm Standard @Creality K3 0.4 nozzle", "0.08mm High Quality @Creality K3 0.4 nozzle"},
            {"0.12mm Standard @Creality K3 0.4 nozzle", "0.12mm High Quality @Creality K3 0.4 nozzle"},
            {"0.16mm Standard @Creality K3 0.4 nozzle", "0.16mm High Quality @Creality K3 0.4 nozzle"},
            {"0.18mm Standard @Creality K3 0.6 nozzle", "0.18mm Balanced Quality @Creality K3 0.6 nozzle"},
            {"0.20mm Standard @Creality K3 0.4 nozzle", "0.20mm High Quality @Creality K3 0.4 nozzle"},
            {"0.24mm Standard @Creality K3 0.6 nozzle", "0.24mm Balanced Quality @Creality K3 0.6 nozzle"},
            {"0.24mm Standard @Creality K3 0.8 nozzle", "0.24mm Balanced Quality @Creality K3 0.8 nozzle"},
            {"0.32mm Standard @Creality K3 0.8 nozzle", "0.32mm Balanced Quality @Creality K3 0.8 nozzle"},
        };
        if (const auto it = previous_process_names.find(preset.name); it != previous_process_names.end())
            names.push_back(it->second);
    }
    return names;
}

void PresetCollection::update_map_system_profile_renamed()
{
	m_map_system_profile_renamed.clear();
	for (Preset &preset : m_presets) {
        // Runtime aliases also serve callers that inspect Preset::renamed_from directly.
        // Preserve existing aliases and make repeated lookup rebuilds idempotent.
        for (const std::string &name : system_preset_previous_names(preset))
            if (std::find(preset.renamed_from.begin(), preset.renamed_from.end(), name) == preset.renamed_from.end())
                preset.renamed_from.push_back(name);
		for (const std::string &renamed_from : preset.renamed_from) {
            const auto [it, success] = m_map_system_profile_renamed.insert(std::pair<std::string, std::string>(renamed_from, preset.name));
            if (!success) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << boost::format("Preset name \"%1%\" was marked as renamed from \"%2%\", though preset name "
                                                          "\"%3%\" was marked as renamed from \"%2%\" as well.") %
                                                preset.name % renamed_from % it->second;
            }
        }
    }
}

void PresetCollection::set_custom_preset_alias(Preset &preset)
{
    if (m_type == Preset::Type::TYPE_FILAMENT && preset.config.has(BBL_JSON_KEY_INHERITS) && preset.config.option<ConfigOptionString>(BBL_JSON_KEY_INHERITS)->value.empty()) {
        std::string alias_name;
        std::string preset_name = preset.name;
        if (alias_name.empty()) {
            size_t end_pos = preset_name.find_first_of("@");
            if (end_pos != std::string::npos) {
                alias_name = preset_name.substr(0, end_pos);
                boost::trim_right(alias_name);
            }
        }
        if (alias_name.empty() || is_alias_exist(alias_name, &preset))
            preset.alias = "";
        else {
            preset.alias = std::move(alias_name);
            m_map_alias_to_profile_name[preset.alias].push_back(preset.name);
            set_printer_hold_alias(preset.alias, preset);
        }
    }
}

std::deque<Preset>::iterator PresetCollection::find_preset_internal(const std::string &name)
{
    auto it = Slic3r::lower_bound_by_predicate(m_presets.begin() + m_num_default_presets, m_presets.end(), [&name](const auto& l) { return l.name < name;  });
    if (it == m_presets.end() || it->name != name) {
        // Preset has not been not found in the sorted list of non-default presets. Try the defaults.
        for (size_t i = 0; i < m_num_default_presets; ++ i)
            if (m_presets[i].name == name) {
                it = m_presets.begin() + i;
                break;
            }
    }
    return it;
}

std::deque<Preset>::iterator PresetCollection::find_preset_internal_by_id(const std::string& setting_id)
    {
    auto it = m_presets.begin() + m_num_default_presets;
    for (; it != m_presets.end(); ++it) {
        if (it->setting_id == setting_id)
            break;
    }
    return it;
}

std::deque<Preset>::iterator 	   PresetCollection::find_preset_renamed(const std::string &name) 
{
    auto it_renamed = m_map_system_profile_renamed.find(name);
    auto it = (it_renamed == m_map_system_profile_renamed.end()) ? m_presets.end() : this->find_preset_internal(it_renamed->second);
    assert((it_renamed == m_map_system_profile_renamed.end()) || (it != m_presets.end() && it->name == it_renamed->second));
    return it;
}

void PresetCollection::set_printer_hold_alias(const std::string &alias, Preset &preset)
{
    auto compatible_printers = dynamic_cast<ConfigOptionStrings *>(preset.config.option("compatible_printers"));
    if (compatible_printers == nullptr) return;
    for (const std::string &printer_name : compatible_printers->values) {
        auto printer_iter = m_printer_hold_alias.find(printer_name);
        if (m_printer_hold_alias.end() == printer_iter) {
            m_printer_hold_alias[printer_name].insert(alias);
        } else {
            auto alias_iter = m_printer_hold_alias[printer_name].find(alias);
            if (m_printer_hold_alias[printer_name].end() == alias_iter) {
                m_printer_hold_alias[printer_name].insert(alias);
            } else {
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << printer_name << "already has alias: " << alias << " and the preset name: " << preset.name;
            }
        }
    }
}

std::string PresetCollection::name() const
{
    switch (this->type()) {
    case Preset::TYPE_PRINT:        return L(PRESET_PRINT_NAME);
    case Preset::TYPE_FILAMENT:     return L(PRESET_FILAMENT_NAME);
    //case Preset::TYPE_SLA_PRINT:    return L("SLA print");
    //case Preset::TYPE_SLA_MATERIAL: return L("SLA material");
    case Preset::TYPE_PRINTER:      return L(PRESET_PRINTER_NAME);
    default:                        return "invalid";
    }
}

//BBS: change directoties by design
std::string PresetCollection::section_name() const
{
    switch (this->type()) {
    case Preset::TYPE_PRINT:        return PRESET_PRINT_NAME;
    case Preset::TYPE_FILAMENT:     return PRESET_FILAMENT_NAME;
    //case Preset::TYPE_SLA_PRINT:    return PRESET_SLA_PRINT_NAME;
    //case Preset::TYPE_SLA_MATERIAL: return PRESET_SLA_MATERIALS_NAME;
    case Preset::TYPE_PRINTER:      return PRESET_PRINTER_NAME;
    default:                        return "invalid";
    }
}

// Used for validating the "inherits" flag when importing user's config bundles.
// Returns names of all system presets including the former names of these presets.
std::vector<std::string> PresetCollection::system_preset_names() const
{
    size_t num = 0;
    for (const Preset &preset : m_presets)
        if (preset.is_system)
            ++ num;
    std::vector<std::string> out;
    out.reserve(num);
    for (const Preset &preset : m_presets)
        if (preset.is_system) {
            out.emplace_back(preset.name);
            out.insert(out.end(), preset.renamed_from.begin(), preset.renamed_from.end());
        }
    std::sort(out.begin(), out.end());
    return out;
}

// Generate a JSON path without overwriting a different preset on the filesystem.
std::string PresetCollection::path_from_name(const std::string &new_name, bool detach) const
{
    const fs::path directory = detach ? fs::path(m_dir_path) / "base" : fs::path(m_dir_path);
    // Keep an existing disambiguated path stable across saves and restarts.
    for (const Preset& preset : m_presets) {
        if (preset.name != new_name || preset.file.empty())
            continue;
        fs::path current(preset.file);
        if (current.parent_path().lexically_normal() == directory.lexically_normal() && fs::exists(current)) {
            const auto owner = preset_file_owner(current);
            if (owner && *owner == new_name)
                return current.make_preferred().string();
        }
    }
    const std::string file_name = PresetSyncUtils::available_filename(new_name, [&](const std::string& candidate) {
        const fs::path path = directory / candidate;
        if (!fs::exists(path))
            return true;
        const auto owner = preset_file_owner(path);
        return owner && *owner == new_name;
    });
    return (directory / file_name).make_preferred().string();
}

std::string PresetCollection::path_for_preset(const Preset &preset) const
{
    return path_from_name(preset.name, is_base_preset(preset));
}

const Preset& PrinterPresetCollection::default_preset_for(const DynamicPrintConfig &config) const
{
    const ConfigOptionEnumGeneric *opt_printer_technology = config.opt<ConfigOptionEnumGeneric>("printer_technology");
    return this->default_preset((opt_printer_technology == nullptr || opt_printer_technology->value == ptFFF) ? 0 : 1);
}

const Preset* PrinterPresetCollection::find_system_preset_by_model_and_variant(const std::string &model_id, const std::string& variant) const
{
    if (model_id.empty()) { return nullptr; }

    const auto it = std::find_if(cbegin(), cend(), [&](const Preset &preset) {
        if (!preset.is_system || preset.config.opt_string("printer_model") != model_id)
            return false;
        if (variant.empty())
            return true;
        return preset.config.opt_string("printer_variant") == variant;
    });

    return it != cend() ? &*it : nullptr;
}

const Preset *PrinterPresetCollection::find_custom_preset_by_model_and_variant(const std::string &model_id, const std::string &variant) const
{
    if (model_id.empty()) { return nullptr; }

    const auto it = std::find_if(cbegin(), cend(), [&](const Preset &preset) {
        if (preset.config.opt_string("printer_model") != model_id)
            return false;
        if (variant.empty())
            return true;
        return preset.config.opt_string("printer_variant") == variant;
    });

    return it != cend() ? &*it : nullptr;
}

bool  PrinterPresetCollection::only_default_printers() const
{
    for (const auto& printer : get_presets()) {
        if (!boost::starts_with(printer.name,"Default") && printer.is_visible)
            return false;
    }
    return true;
}
// -------------------------
// ***  PhysicalPrinter  ***
// -------------------------

std::string PhysicalPrinter::separator()
{
    return " * ";
}

static std::vector<std::string> s_PhysicalPrinter_opts {
    "preset_name", // temporary option to compatibility with older Slicer
    "preset_names",
    "printer_technology",
    "bbl_use_printhost",
    "host_type",
    "print_host",
    "print_host_webui",
    "printhost_apikey",
    "printhost_cafile",
    "printhost_port",
    "printhost_authorization_type",
    // HTTP digest authentization (RFC 2617)
    "printhost_user",
    "printhost_password",
    "printhost_ssl_ignore_revoke"
};

const std::vector<std::string>& PhysicalPrinter::printer_options()
{
    return s_PhysicalPrinter_opts;
}

std::vector<std::string> PhysicalPrinter::presets_with_print_host_information(const PrinterPresetCollection& printer_presets)
{
    std::vector<std::string> presets;
    for (const Preset& preset : printer_presets)
        if (has_print_host_information(preset.config))
            presets.emplace_back(preset.name);

    return presets;
}

bool PhysicalPrinter::has_print_host_information(const DynamicPrintConfig& config)
{
    return false;
}

const std::set<std::string>& PhysicalPrinter::get_preset_names() const
{
    return preset_names;
}

// temporary workaround for compatibility with older Slicer
static void update_preset_name_option(const std::set<std::string>& preset_names, DynamicPrintConfig& config)
{
    std::string name;
    for (auto el : preset_names)
        name += el + ";";
    name.pop_back();
    config.set_key_value("preset_name", new ConfigOptionString(name));
}

void PhysicalPrinter::update_preset_names_in_config()
{
    if (!preset_names.empty()) {
        std::vector<std::string>& values = config.option<ConfigOptionStrings>("preset_names")->values;
        values.clear();
        for (auto preset : preset_names)
            values.push_back(preset);

        // temporary workaround for compatibility with older Slicer
        update_preset_name_option(preset_names, config);
    }
}

void PhysicalPrinter::save(const std::string& file_name_from, const std::string& file_name_to)
{
    // rename the file
    boost::nowide::rename(file_name_from.data(), file_name_to.data());
    this->file = file_name_to;
    // save configuration
    //BBS: change to save
    //this->config.save(this->file);
    this->config.save_to_json(this->file, std::string("Physical_Printer"), std::string("User"), std::string(SLIC3R_VERSION));
}

void PhysicalPrinter::update_from_preset(const Preset& preset)
{
    config.apply_only(preset.config, printer_options(), true);
    // add preset names to the options list
    preset_names.emplace(preset.name);
    update_preset_names_in_config();
}

void PhysicalPrinter::update_from_config(const DynamicPrintConfig& new_config)
{
    config.apply_only(new_config, printer_options(), false);

    const std::vector<std::string>& values = config.option<ConfigOptionStrings>("preset_names")->values;

    if (values.empty())
        preset_names.clear();
    else {
        for (const std::string& val : values)
            preset_names.emplace(val);
        // temporary workaround for compatibility with older Slicer
        update_preset_name_option(preset_names, config);
    }
}

void PhysicalPrinter::reset_presets()
{
    return preset_names.clear();
}

bool PhysicalPrinter::add_preset(const std::string& preset_name)
{
    return preset_names.emplace(preset_name).second;
}

bool PhysicalPrinter::delete_preset(const std::string& preset_name)
{
    return preset_names.erase(preset_name) > 0;
}

PhysicalPrinter::PhysicalPrinter(const std::string& name, const DynamicPrintConfig& default_config) :
    name(name), config(default_config)
{
    update_from_config(config);
}

PhysicalPrinter::PhysicalPrinter(const std::string& name, const DynamicPrintConfig &default_config, const Preset& preset) :
    name(name), config(default_config)
{
    update_from_preset(preset);
}

void PhysicalPrinter::set_name(const std::string& name)
{
    this->name = name;
}

std::string PhysicalPrinter::get_full_name(std::string preset_name) const
{
    return name + separator() + preset_name;
}

std::string PhysicalPrinter::get_short_name(std::string full_name)
{
    int pos = full_name.find(separator());
    if (pos > 0)
        boost::erase_tail(full_name, full_name.length() - pos);
    return full_name;
}

std::string PhysicalPrinter::get_preset_name(std::string name)
{
    int pos = name.find(separator());
    boost::erase_head(name, pos + 3);
    return Preset::remove_suffix_modified(name);
}


// -----------------------------------
// ***  PhysicalPrinterCollection  ***
// -----------------------------------

PhysicalPrinterCollection::PhysicalPrinterCollection( const std::vector<std::string>& keys)
{
    // Default config for a physical printer containing all key/value pairs of PhysicalPrinter::printer_options().
    for (const std::string &key : keys) {
        const ConfigOptionDef *opt = print_config_def.get(key);
        assert(opt);
        assert(opt->default_value);
        m_default_config.set_key_value(key, opt->default_value->clone());
    }
}

// Load all printers found in dir_path.
// Throws an exception on error.
void PhysicalPrinterCollection::load_printers(
    const std::string& dir_path, const std::string& subdir,
    PresetsConfigSubstitutions& substitutions, ForwardCompatibilitySubstitutionRule substitution_rule)
{
    // Don't use boost::filesystem::canonical() on Windows, it is broken in regard to reparse points,
    // see https://github.com/prusa3d/PrusaSlicer/issues/732
    boost::filesystem::path dir = boost::filesystem::absolute(boost::filesystem::path(dir_path) / subdir).make_preferred();
    m_dir_path = dir.string();
    if(!boost::filesystem::exists(dir))
        return;
    std::string errors_cummulative;
    // Store the loaded printers into a new vector, otherwise the binary search for already existing presets would be broken.
    std::deque<PhysicalPrinter> printers_loaded;
    //BBS: change to json format
    for (auto& dir_entry : boost::filesystem::directory_iterator(dir))
    {
        std::string file_name = dir_entry.path().filename().string();
        //if (Slic3r::is_ini_file(dir_entry)) {
        if (Slic3r::is_json_file(file_name)) {
            // Remove the .json suffix.
            std::string name = file_name.erase(file_name.size() - 5);
            if (this->find_printer(name, false)) {
                // This happens when there's is a preset (most likely legacy one) with the same name as a system preset
                // that's already been loaded from a bundle.
                BOOST_LOG_TRIVIAL(warning) << "Printer already present, not loading: " << name;
                continue;
            }
            try {
                PhysicalPrinter printer(name, this->default_config());
                printer.file = dir_entry.path().string();
                // Load the preset file, apply preset values on top of defaults.
                try {
                    DynamicPrintConfig config;
                    //ConfigSubstitutions config_substitutions = config.load_from_ini(printer.file, substitution_rule);
                    std::map<std::string, std::string> key_values;
                    std::string reason;
                    ConfigSubstitutions config_substitutions = config.load_from_json(printer.file, substitution_rule, key_values, reason);
                    if (! config_substitutions.empty())
                        substitutions.push_back({ name, Preset::TYPE_PHYSICAL_PRINTER, PresetConfigSubstitutions::Source::UserFile, printer.file, std::move(config_substitutions) });
                    printer.update_from_config(config);
                    printer.loaded = true;
                }
                catch (const std::ifstream::failure& err) {
                    throw Slic3r::RuntimeError(std::string("The selected preset cannot be loaded: ") + printer.file + "\n\tReason: " + err.what());
                }
                catch (const std::runtime_error& err) {
                    throw Slic3r::RuntimeError(std::string("Failed loading the preset file: ") + printer.file + "\n\tReason: " + err.what());
                }
                printers_loaded.emplace_back(printer);
            }
            catch (const std::runtime_error& err) {
                errors_cummulative += err.what();
                errors_cummulative += "\n";
            }
        }
    }
    m_printers.insert(m_printers.end(), std::make_move_iterator(printers_loaded.begin()), std::make_move_iterator(printers_loaded.end()));
    std::sort(m_printers.begin(), m_printers.end());
    if (!errors_cummulative.empty())
        throw Slic3r::RuntimeError(errors_cummulative);
}

void PhysicalPrinterCollection::load_printer(const std::string& path, const std::string& name, DynamicPrintConfig&& config, bool select, bool save/* = false*/)
{
    auto it = this->find_printer_internal(name);
    if (it == m_printers.end() || it->name != name) {
        // The preset was not found. Create a new preset.
        it = m_printers.emplace(it, PhysicalPrinter(name, config));
    }

    it->file = path;
    it->config = std::move(config);
    it->loaded = true;
    if (select)
        this->select_printer(*it);

    if (save)
        it->save(nullptr);
}

// if there is saved user presets, contains information about "Print Host upload",
// Create default printers with this presets
// Note! "Print Host upload" options will be cleared after physical printer creations
void PhysicalPrinterCollection::load_printers_from_presets(PrinterPresetCollection& printer_presets)
{
//BBS
#if 0
    int cnt=0;
    for (Preset& preset: printer_presets) {
        DynamicPrintConfig& config = preset.config;
        for(const char* option : legacy_print_host_options) {
            if (!config.opt_string(option).empty()) {
                // check if printer with those "Print Host upload" options already exist
                PhysicalPrinter* existed_printer = find_printer_with_same_config(config);
                if (existed_printer)
                    // just add preset for this printer
                    existed_printer->add_preset(preset.name);
                else {
                    std::string new_printer_name = (boost::format("Printer %1%") % ++cnt ).str();
                    while (find_printer(new_printer_name))
                        new_printer_name = (boost::format("Printer %1%") % ++cnt).str();

                    // create new printer from this preset
                    PhysicalPrinter printer(new_printer_name, this->default_config(), preset);
                    printer.loaded = true;
                    save_printer(printer);
                }

                // erase "Print Host upload" information from the preset
                for (const char *opt : legacy_print_host_options)
                    config.opt_string(opt).clear();
                // save changes for preset
                preset.save(nullptr);

                // update those changes for edited preset if it's equal to the preset
                Preset& edited = printer_presets.get_edited_preset();
                if (preset.name == edited.name) {
                    for (const char *opt : legacy_print_host_options)
                        edited.config.opt_string(opt).clear();
                }

                break;
            }
        }
    }
#endif
}

PhysicalPrinter* PhysicalPrinterCollection::find_printer( const std::string& name, bool case_sensitive_search)
{
    auto it = this->find_printer_internal(name, case_sensitive_search);

    // Ensure that a temporary copy is returned if the preset found is currently selected.
    auto is_equal_name = [name, case_sensitive_search](const std::string& in_name) {
        if (case_sensitive_search)
            return in_name == name;
        return boost::to_lower_copy<std::string>(in_name) == boost::to_lower_copy<std::string>(name);
    };

    if (it == m_printers.end() || !is_equal_name(it->name))
        return nullptr;
    return &this->printer(it - m_printers.begin());
}

std::deque<PhysicalPrinter>::iterator PhysicalPrinterCollection::find_printer_internal(const std::string& name, bool case_sensitive_search/* = true*/)
{
    if (case_sensitive_search)
        return Slic3r::lower_bound_by_predicate(m_printers.begin(), m_printers.end(), [&name](const auto& l) { return l.name < name;  });

    std::string low_name = boost::to_lower_copy<std::string>(name);

    size_t i = 0;
    for (const PhysicalPrinter& printer : m_printers) {
        if (boost::to_lower_copy<std::string>(printer.name) == low_name)
            break;
        i++;
    }
    if (i == m_printers.size())
        return m_printers.end();

    return m_printers.begin() + i;
}

// Generate a JSON path without overwriting a different preset on the filesystem.
std::string PhysicalPrinterCollection::path_from_name(const std::string& new_name) const
{
    //BBS: change to json format
    //std::string file_name = boost::iends_with(new_name, ".ini") ? new_name : (new_name + ".ini");
    std::string file_name = boost::iends_with(new_name, ".json") ? new_name : (new_name + ".json");
    return (boost::filesystem::path(m_dir_path) / file_name).make_preferred().string();
}

void PhysicalPrinterCollection::save_printer(PhysicalPrinter& edited_printer, const std::string& renamed_from/* = ""*/)
{
    // controll and update preset_names in edited_printer config
    edited_printer.update_preset_names_in_config();

    std::string name = renamed_from.empty() ? edited_printer.name : renamed_from;
    // 1) Find the printer with a new_name or create a new one,
    // initialize it with the edited config.
    auto it = this->find_printer_internal(name);
    if (it != m_printers.end() && it->name == name) {
        // Printer with the same name found.
        // Overwriting an existing preset.
        it->config = std::move(edited_printer.config);
        it->name = edited_printer.name;
        it->preset_names = edited_printer.preset_names;
        // sort printers and get new it
        std::sort(m_printers.begin(), m_printers.end());
        it = this->find_printer_internal(edited_printer.name);
    }
    else {
        // Creating a new printer.
        it = m_printers.emplace(it, edited_printer);
    }
    assert(it != m_printers.end());

    // 2) Save printer
    PhysicalPrinter& printer = *it;
    if (printer.file.empty())
        printer.file = this->path_from_name(printer.name);

    if (printer.file == this->path_from_name(printer.name))
        printer.save(nullptr);
    else
        // if printer was renamed, we should rename a file and than save the config
        printer.save(printer.file, this->path_from_name(printer.name));

    // update idx_selected
    m_idx_selected = it - m_printers.begin();
}

bool PhysicalPrinterCollection::delete_printer(const std::string& name)
{
    auto it = this->find_printer_internal(name);
    if (it == m_printers.end())
        return false;

    const PhysicalPrinter& printer = *it;
    // Erase the preset file.
    boost::nowide::remove(printer.file.c_str());
    m_printers.erase(it);
    return true;
}

bool PhysicalPrinterCollection::delete_selected_printer()
{
    if (!has_selection())
        return false;
    const PhysicalPrinter& printer = this->get_selected_printer();

    // Erase the preset file.
    boost::nowide::remove(printer.file.c_str());
    // Remove the preset from the list.
    m_printers.erase(m_printers.begin() + m_idx_selected);
    // unselect all printers
    unselect_printer();

    return true;
}

bool PhysicalPrinterCollection::delete_preset_from_printers( const std::string& preset_name)
{
    std::vector<std::string> printers_for_delete;
    for (PhysicalPrinter& printer : m_printers) {
        if (printer.preset_names.size() == 1 && *printer.preset_names.begin() == preset_name)
            printers_for_delete.emplace_back(printer.name);
        else if (printer.delete_preset(preset_name))
            save_printer(printer);
    }

    if (!printers_for_delete.empty())
        for (const std::string& printer_name : printers_for_delete)
            delete_printer(printer_name);

    unselect_printer();
    return true;
}

// Get list of printers which have more than one preset and "preset_names" preset is one of them
std::vector<std::string> PhysicalPrinterCollection::get_printers_with_preset(const std::string& preset_name)
{
    std::vector<std::string> printers;

    for (auto printer : m_printers) {
        if (printer.preset_names.size() == 1)
            continue;
        if (printer.preset_names.find(preset_name) != printer.preset_names.end())
            printers.emplace_back(printer.name);
    }

    return printers;
}

// Get list of printers which has only "preset_names" preset
std::vector<std::string> PhysicalPrinterCollection::get_printers_with_only_preset(const std::string& preset_name)
{
    std::vector<std::string> printers;

    for (auto printer : m_printers)
        if (printer.preset_names.size() == 1 && *printer.preset_names.begin() == preset_name)
            printers.emplace_back(printer.name);

    return printers;
}

std::string PhysicalPrinterCollection::get_selected_full_printer_name() const
{
    return (m_idx_selected == size_t(-1)) ? std::string() : this->get_selected_printer().get_full_name(m_selected_preset);
}

void PhysicalPrinterCollection::select_printer(const std::string& full_name)
{
    std::string printer_name = PhysicalPrinter::get_short_name(full_name);
    auto it = this->find_printer_internal(printer_name);
    if (it == m_printers.end()) {
        unselect_printer();
        return;
    }

    // update idx_selected
    m_idx_selected = it - m_printers.begin();

    // update name of the currently selected preset
    if (printer_name == full_name)
        // use first preset in the list
        m_selected_preset = *it->preset_names.begin();
    else
        m_selected_preset = it->get_preset_name(full_name);
}

void PhysicalPrinterCollection::select_printer(const std::string& printer_name, const std::string& preset_name)
{
    if (preset_name.empty())
        return select_printer(printer_name);
    return select_printer(printer_name + PhysicalPrinter::separator() + preset_name);
}

void PhysicalPrinterCollection::select_printer(const PhysicalPrinter& printer)
{
    return select_printer(printer.name);
}

bool PhysicalPrinterCollection::has_selection() const
{
    return m_idx_selected != size_t(-1);
}

void PhysicalPrinterCollection::unselect_printer()
{
    m_idx_selected = size_t(-1);
    m_selected_preset.clear();
}

bool PhysicalPrinterCollection::is_selected(PhysicalPrinterCollection::ConstIterator it, const std::string& preset_name) const
{
    return  m_idx_selected      == size_t(it - m_printers.begin()) &&
            m_selected_preset   == preset_name;
}

namespace PresetUtils {
	const VendorProfile::PrinterModel* system_printer_model(const Preset &preset)
	{
		const VendorProfile::PrinterModel *out = nullptr;
		if (preset.vendor != nullptr) {
			auto *printer_model = preset.config.opt<ConfigOptionString>("printer_model");
			if (printer_model != nullptr && ! printer_model->value.empty()) {
				auto it = std::find_if(preset.vendor->models.begin(), preset.vendor->models.end(), [printer_model](const VendorProfile::PrinterModel &pm) { return pm.id == printer_model->value; });
				if (it != preset.vendor->models.end())
					out = &(*it);
			}
		}
		return out;
	}

    std::string system_printer_bed_model(const Preset& preset)
    {
        std::string out;
        const VendorProfile::PrinterModel* pm = PresetUtils::system_printer_model(preset);
        if (pm != nullptr && !pm->bed_model.empty()) {
            const auto bed_model_filename = [&]() -> std::string {
                if (preset.vendor->id != "Creality")
                    return pm->bed_model;

                auto matches_id = [&](const char* candidate) {
                    return candidate != nullptr && (
                        pm->name == candidate || pm->id == candidate || pm->model_id == candidate);
                };
                auto matches_model = [&](const char* file, const char* id1 = nullptr, const char* id2 = nullptr,
                                         const char* id3 = nullptr, const char* id4 = nullptr) {
                    if (pm->bed_model == file)
                        return true;
                    return matches_id(id1) || matches_id(id2) || matches_id(id3) || matches_id(id4);
                };

                // Prefer explicit dedicated bed models when available; otherwise keep legacy K1 default.
                if(pm->name.find("SPARKX") != std::string::npos || pm->id.find("SPARKX") != std::string::npos)
                    return "Creality F022_buildplate_model.stl";
                if (matches_model("Creality F022_buildplate_model.stl", "Creality F022", "Creality_F022"))
                    return "Creality F022_buildplate_model.stl";
                if (matches_model("Creality K2_buildplate_model.stl", "Creality K2", "Creality_K2"))
                    return "Creality K2_buildplate_model.stl";
                if (matches_model("Creality K2 Pro_buildplate_model.stl", "Creality K2 Pro", "Creality_K2_Pro"))
                    return "Creality K2 Pro_buildplate_model.stl";
                if (matches_model("Creality K2 Plus_buildplate_model.stl", "Creality K2 Plus", "Creality_K2_Plus"))
                    return "Creality K2 Plus_buildplate_model.stl";
                return "creality_k1_buildplate_model.stl";
            }();

            out = Slic3r::data_dir() + "/vendor/" + preset.vendor->id + "/" + bed_model_filename;
            if (!boost::filesystem::exists(boost::filesystem::path(out))) {
                out = Slic3r::resources_dir() + "/profiles/" + preset.vendor->id + "/" + bed_model_filename;
            }
        }
        return out;
    }

    std::string system_printer_bed_texture(const Preset& preset)
    {
        std::string out;
        const VendorProfile::PrinterModel* pm = PresetUtils::system_printer_model(preset);
        if (pm != nullptr && !pm->bed_texture.empty()) {
            out = Slic3r::data_dir() + "/vendor/" + preset.vendor->id + "/";
            out += (preset.vendor->id == "Creality") ? "creality_k1_buildplate_texture.png" : pm->bed_texture;
            if (!boost::filesystem::exists(boost::filesystem::path(out))) {
                out = Slic3r::resources_dir() + "/profiles/" + preset.vendor->id + "/";
                out += (preset.vendor->id == "Creality") ? "creality_k1_buildplate_texture.png" : pm->bed_texture;
            }
        }
        return out;
    }

    std::string system_printer_hotend_model(const Preset& preset)
    {
        std::string out;
        const VendorProfile::PrinterModel* pm = PresetUtils::system_printer_model(preset);
        if (pm != nullptr && !pm->hotend_model.empty()) {
            out = Slic3r::data_dir() + "/vendor/" + preset.vendor->id + "/" + pm->hotend_model;
            if (!boost::filesystem::exists(boost::filesystem::path(out)))
                out = Slic3r::resources_dir() + "/profiles/" + preset.vendor->id + "/" + pm->hotend_model;
        }
        
        if (out.empty() ||!boost::filesystem::exists(boost::filesystem::path(out)))
            out = Slic3r::resources_dir() + "/profiles/hotend.stl";
        return out;
    }
} // namespace PresetUtils

} // namespace Slic3r
