#include "slic3r/GUI/NativeProfileBundle.hpp"
#include "libslic3r/NozzleProfileMigration.hpp"
#include "slic3r/GUI/ProfileFileTransaction.hpp"
#ifdef NATIVE_PROFILE_ENGINE_TESTS
#include "slic3r/GUI/NativeProfileValidation.hpp"
#endif
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace native = Slic3r::GUI::NativeProfileBundle;
namespace fs = std::filesystem;
using native::Json;
using Slic3r::GUI::ProfileFileTransaction;

static void check(bool ok, const std::string& message) { native::require(ok, message); }
template<class F> static void rejects(F action, const char* message)
{
    bool rejected = false;
    try { action(); } catch (const std::exception&) { rejected = true; }
    check(rejected, message);
}

struct Fixture {
    Json manifest {
        {"format", "creality-native-preset-bundle"}, {"format_version", 2},
        {"vendor", "Creality"}, {"printer_int_name", "F039"}, {"printer_model", "Creality K3"},
        {"package_id", "Creality/F039"}, {"package_version", "1796131936809"},
        {"supported_nozzle_diameters", {"0.4"}}, {"multi_diameter_base_printer", "Creality K3 0.4 nozzle"},
        {"client_requirements", {{"required_capabilities", {"native-preset-bundle-v2", "transactional-model-profile-install"}},
                                  {"builtin_resources", Json::array()}}},
        {"compatibility", {{"required_capabilities", Json::array()}}},
        {"dependencies", {{"external_preset_templates", Json::array()}, {"client_graphical_assets", Json::array()}}},
        {"installation", {{"ownership_scope", "Creality/F039"}, {"target_vendor_directory", "system/Creality"},
                          {"mode", "atomic-model-package-update"}}}
    };
    std::map<std::string, std::string> files;
    Fixture()
    {
        for (const auto& [group, type] : native::groups) manifest[group] = Json::array();
        add("machine_model_list", "machine/model.json", "machine/model.json", "machine_model",
            {{"name", "Creality K3"}, {"type", "machine_model"}});
        add("machine_list", "templates/machine/base.json", "machine/base.json", "template",
            {{"name", "Creality K3"}, {"type", "machine"}, {"printer_model", "Creality K3"},
             {"printer_nozzle_types", {"Direct Drive Standard"}}});
        add("machine_list", "machine/printer.json", "machine/printer.json", "preset",
            {{"name", "Creality K3 0.4 nozzle"}, {"type", "machine"}, {"inherits", "Creality K3"},
             {"printer_variant", "0.4"}, {"nozzle_diameter", {"0.4", "0.4", "0.4", "0.4"}},
             {"default_print_profile", "Process"}, {"default_filament_profile", {"Material"}}, {"setting_id", "M1"}});
        add("process_list", "templates/process/base.json", "process/base.json", "template",
            {{"name", "Process template"}, {"type", "process"}, {"layer_height", "0.2"},
             {"enable_overhang_speed", {"1"}}, {"overhang_3_4_speed", {"30%"}}});
        add("process_list", "process/process.json", "process/process.json", "preset",
            {{"name", "Process"}, {"type", "process"}, {"inherits", "Process template"},
             {"compatible_printers", {"Creality K3 0.4 nozzle"}}, {"setting_id", "P1"}});
        add("filament_list", "filament/material.json", "filament/material.json", "preset",
            {{"name", "Material"}, {"type", "filament"}, {"compatible_printers", {"Creality K3 0.4 nozzle"}},
             {"activate_chamber_temp_control", {"0"}}, {"setting_id", "F1"}});
    }
    void add(const std::string& group, const std::string& archive, const std::string& path,
             const std::string& role, Json data)
    {
        if (role != "machine_model") {
            data["from"] = "system";
            data["instantiation"] = role == "template" ? "false" : "true";
        }
        files[archive] = data.dump(4) + "\n";
        manifest[group].push_back({{"archive_path", archive}, {"sub_path", path}, {"name", data["name"]},
                                   {"role", role}, {"sha256", native::sha256(files[archive])}});
    }
    void change(const std::string& archive, const std::function<void(Json&)>& mutate)
    {
        Json data = Json::parse(files.at(archive)); mutate(data); files[archive] = data.dump();
        for (const auto& [group, type] : native::groups)
            for (auto& item : manifest[group])
                if (item["archive_path"] == archive) item["sha256"] = native::sha256(files[archive]);
    }
    native::Bundle read() const
    {
        return native::read(manifest, [&](const std::string& path) { return files.at(path); },
            validate, "F039", "Creality K3");
    }
    static void validate(const Json& profile)
    {
#ifdef NATIVE_PROFILE_ENGINE_TESTS
        Slic3r::GUI::validate_native_profile(profile);
#endif
    }
};

static void write(const fs::path& path, const std::string& bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output << bytes;
}
static std::string read_file(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Missing test file: " + path.u8string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

int main(int argc, char** argv)
{
    const fs::path temporary = fs::temp_directory_path() /
        ("native-package-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        for (const std::string prefix : {"printer", "print", "filament"}) {
            const auto key = prefix + "_nozzle_types";
            const auto legacy = prefix + "_nozzle_type";
            Json data = {{legacy, {"Direct Drive Standard", "Direct Drive 4IN1 Standard"}}, {key, Json::array()}};
            if (prefix == "filament") {
                data["enable_pressure_advance"] = {"1", "1"};
                data["pressure_advance"] = {"0.049", "0.17"};
            }
#ifdef NATIVE_PROFILE_ENGINE_TESTS
            Slic3r::GUI::validate_native_profile(data);
#endif
            const auto expected = data.at(legacy);
            Slic3r::normalize_nozzle_type_keys(data);
            check(!data.contains(legacy) && data.at(key) == expected, "Legacy rows must retain their order");
            if (prefix == "filament")
                check(data.at("pressure_advance") == Json::array({"0.049", "0.17"}), "Preserve both PA coefficients");
            data[legacy] = expected;
            Slic3r::normalize_nozzle_type_keys(data);
            data[legacy] = {"Bowden Standard"};
            rejects([&] { Slic3r::normalize_nozzle_type_keys(data); }, "Reject conflicting type columns");
        }
#ifdef NATIVE_PROFILE_ENGINE_TESTS
        {
            using namespace Slic3r;
            DynamicPrintConfig material;
            material.set_key_value("filament_nozzle_types",
                new ConfigOptionStrings{"Direct Drive 4IN1 Standard", "Direct Drive Standard"});
            material.set_key_value("enable_pressure_advance", new ConfigOptionBools{true, true});
            material.set_key_value("pressure_advance", new ConfigOptionFloats{0.17, 0.049});
            const int right = find_nozzle_type_parameter_row(material, NozzleParameterTable::Filament, etDirectDrive4IN1, nvtStandard);
            const int left = find_nozzle_type_parameter_row(material, NozzleParameterTable::Filament, etDirectDrive, nvtStandard);
            check(right == 0 && left == 1 && material.opt_float("pressure_advance", right) == 0.17 &&
                  material.opt_float("pressure_advance", left) == 0.049, "F055 PA must follow drive identity in reordered rows");
        }
#endif
        Fixture fixture;
        const auto bundle = fixture.read();
        check(bundle.entries.size() == 6, "All template and selectable profiles must load");
#ifdef NATIVE_PROFILE_ENGINE_TESTS
        for (const auto& field : std::vector<std::pair<std::string, Json>> {
                {"enable_overhang_speed", "1"}, {"overhang_3_4_speed", "30%"},
                {"layer_height", Json::array({"0.2"})}, {"prime_tower_enhance_type", "invalid-enum"},
                {"unknown_native_key", "1"}}) {
            auto invalid = fixture;
            invalid.change("templates/process/base.json", [&](Json& p) { p[field.first] = field.second; });
            rejects([&] { invalid.read(); }, "Engine parameter type/enum must reject before installation");
        }
        auto invalid = fixture;
        invalid.change("filament/material.json", [](Json& p) { p["activate_chamber_temp_control"] = {true}; });
        rejects([&] { invalid.read(); }, "Vectors must contain native strings");
#endif
        auto bad = fixture;
        bad.files["process/process.json"] += " ";
        rejects([&] { bad.read(); }, "Checksum damage must fail");
        bad = fixture; bad.manifest["format_version"] = 3;
        rejects([&] { bad.read(); }, "Future formats must fail");
        bad = fixture; bad.manifest["client_requirements"]["required_capabilities"].push_back("future-engine");
        rejects([&] { bad.read(); }, "Unknown capabilities must fail");
        bad = fixture; bad.manifest["printer_int_name"] = "F008";
        rejects([&] { bad.read(); }, "Wrong printer package must fail");
        bad = fixture; bad.manifest["supported_nozzle_diameters"].push_back("0.8");
        rejects([&] { bad.read(); }, "Missing declared nozzle must fail");
        for (const auto* path : {"../user.json", "machine/../user.json", "machine/C:evil.json",
                                "machine\\evil.json", "machine/NUL.json", "machine/base.json "}) {
            bad = fixture; bad.manifest["machine_list"][0]["sub_path"] = path;
            rejects([&] { bad.read(); }, "Unsafe destination must fail");
        }
        bad = fixture; bad.manifest["machine_list"][1]["sub_path"] = "machine/BASE.json";
        rejects([&] { bad.read(); }, "Case-insensitive filename collision must fail");
        bad = fixture; bad.change("templates/process/base.json", [](Json& p) { p["inherits"] = "Process"; });
        rejects([&] { bad.read(); }, "Inheritance cycle must fail");
        bad = fixture; bad.change("process/process.json", [](Json& p) { p["inherits"] = "Missing"; });
        rejects([&] { bad.read(); }, "Missing inheritance must fail");
        bad = fixture; bad.change("machine/printer.json", [](Json& p) { p["default_print_profile"] = "Missing"; });
        rejects([&] { bad.read(); }, "Missing default must fail");
        bad = fixture; bad.change("filament/material.json", [](Json& p) { p["compatible_printers"] = {"Foreign printer"}; });
        rejects([&] { bad.read(); }, "Foreign compatibility must fail");

        Json index;
        std::map<std::string, std::string> installed;
        for (const auto& [group, type] : native::groups) index[group] = Json::array();
        for (const auto& entry : bundle.entries) {
            index[entry.group].push_back({{"name", entry.name}, {"sub_path", entry.path}});
            installed[entry.path] = entry.bytes;
        }
        auto reader = [&](const std::string& path) { return installed.at(path); };
        auto owned = native::model_owned_paths(index, reader, "Creality K3");
        check(owned.size() == 6, "Bootstrap must include model-scoped templates");
        auto plan = native::plan(bundle, index, owned, reader);
        check(plan.index == index && plan.remove.empty(), "Repeated package must be idempotent");
        // A native manifest can list a preset before its base, including nested templates.
        Fixture unordered = fixture;
        unordered.add("process_list", "templates/process/root.json", "process/root.json", "template",
                      {{"name", "Process root"}, {"type", "process"}});
        unordered.change("templates/process/base.json", [](Json& profile) { profile["inherits"] = "Process root"; });
        auto& processes = unordered.manifest["process_list"];
        std::swap(processes[0], processes[1]); // child, intermediate, root
        const auto ordered_plan = native::plan(unordered.read(), index, owned, reader);
        const auto& ordered_processes = ordered_plan.index.at("process_list");
        check(ordered_processes.size() == 3 && ordered_processes[0].at("name") == "Process root" &&
              ordered_processes[1].at("name") == "Process template" && ordered_processes[2].at("name") == "Process",
              "Install the complete inheritance chain in sequential loader order");
        // A system destination is authoritative even with an empty receipt and
        // corrupt on-disk contents, whether or not the vendor index lists it.
        installed["process/process.json"] = "{invalid";
        check(native::plan(bundle, index, {}, reader).index == index, "Replace an unowned indexed destination");
        Json stale_index = index;
        stale_index["process_list"].erase(1);
        check(native::plan(bundle, stale_index, {}, reader).index == index, "Adopt an unindexed system file");
#ifdef _WIN32
        Json windows_index = index;
        windows_index["process_list"][1]["sub_path"] = "process/PROCESS.json";
        const auto recased = native::plan(bundle, windows_index, {"process/PROCESS.json"}, reader);
        check(recased.index == index && recased.remove.empty(), "Keep the replacement after a case-only rename");
#endif
        installed["process/process.json"] = fixture.files.at("process/process.json");
        index["process_list"].push_back({{"name", "Other process"}, {"sub_path", "process/other.json"}});
        installed["process/other.json"] = Json({{"name", "Other process"}, {"type", "process"},
            {"compatible_printers", {"Other printer"}}, {"inherits", "Process template"}}).dump();
        owned = native::model_owned_paths(index, reader, "Creality K3");
        check(!owned.count("process/base.json"), "Shared template cannot become owned");
        plan = native::plan(bundle, index, owned, reader);
        check(plan.index["process_list"] == index["process_list"], "Load a replaced shared template before its dependents");
        auto renamed_template = bundle;
        for (auto& entry : renamed_template.entries)
            if (entry.name == "Process template") entry.name = "Replacement template";
        rejects([&] { native::plan(renamed_template, index, owned, reader); }, "Keep retained inheritance resolvable");
        installed["process/other.json"] = Json({{"name", "Other process"}, {"type", "process"},
            {"compatible_printers", {"Other printer"}}}).dump();
        index["process_list"].push_back({{"name", "Obsolete K3 process"}, {"sub_path", "process/obsolete.json"}});
        installed["process/obsolete.json"] = Json({{"name", "Obsolete K3 process"}, {"type", "process"},
            {"compatible_printers", {"Creality K3 0.4 nozzle"}}}).dump();
        owned = native::model_owned_paths(index, reader, "Creality K3");
        plan = native::plan(bundle, index, owned, reader);
        check(plan.remove == std::vector<std::string>{"process/obsolete.json"}, "Remove only owned obsolete paths");
        check(plan.index["process_list"][0]["name"] == "Other process", "Preserve other model index");
        Json cache {{"Creality", {{{"name", "Other"}, {"showVersion", "V1"}, {"nozzleDiameter", {"0.4"}}}}}};
        native::update_versions(cache, bundle, "V2.0.2");
        native::update_versions(cache, bundle, "V2.0.2");
        check(cache["Creality"].size() == 2 && cache["Creality"][0]["showVersion"] == "V1", "Version upsert is scoped/idempotent");

        // Fail after each possible mutation: overwritten file, new file, removed
        // obsolete file, vendor index, display version, and ownership receipt.
        const std::vector<std::string> paths {"profile.json", "new.json", "obsolete.json", "index.json", "version.json", "receipt.json"};
        for (size_t fail_after = 1; fail_after <= paths.size(); ++fail_after) {
            const auto root = temporary / std::to_string(fail_after);
            for (const auto& path : paths) if (path != "new.json") write(root / path, "original-" + path);
            try {
                ProfileFileTransaction transaction(root / "backup");
                for (size_t i = 0; i < fail_after; ++i) {
                    const auto target = root / paths[i];
                    transaction.track(target);
                    transaction.track(target); // Duplicate tracking must retain original bytes.
                    if (paths[i] == "obsolete.json") fs::remove(target);
                    else write(target, "replacement");
                }
                throw std::runtime_error("Injected write failure");
            } catch (const std::runtime_error&) {}
            for (const auto& path : paths)
                check(path == "new.json" ? !fs::exists(root / path) : read_file(root / path) == "original-" + path,
                      "Every file/index/receipt must roll back");
        }
        {
            ProfileFileTransaction transaction(temporary / "commit-backup");
            transaction.track(temporary / "committed.json");
            write(temporary / "committed.json", "committed"); transaction.commit();
        }
        check(read_file(temporary / "committed.json") == "committed", "Commit must retain writes");

        // Optional real package + full vendor index integration (no user data writes).
        if (argc >= 3) {
            const fs::path package = fs::u8path(argv[1]), vendor = fs::u8path(argv[2]);
            const auto actual = native::read(Json::parse(read_file(package / "manifest.json")),
                [&](const std::string& p) { return read_file(package / fs::u8path(p)); }, Fixture::validate, "F039", "Creality K3");
            check(actual.entries.size() == 171, "Real F039 must contain 171 entries");
            const auto vendor_index = Json::parse(read_file(vendor.parent_path() / "Creality.json"));
            auto read_vendor = [&](const std::string& p) { return read_file(vendor / fs::u8path(p)); };
            const auto actual_owned = native::model_owned_paths(vendor_index, read_vendor, "Creality K3");
            const auto actual_plan = native::plan(actual, vendor_index, actual_owned, read_vendor);
            check(actual_owned.size() == 171 && actual_plan.remove.empty(), "Real ownership must match the imported package");
            Json receipts {{"Creality", Json::array()}};
            native::update_versions(receipts, actual, "V2.0.2");
            check(receipts["Creality"].size() == 4, "One package must advance all four nozzle receipts");
            if (argc == 4) {
                const fs::path baseline = fs::u8path(argv[3]);
                const auto before_index = Json::parse(read_file(baseline / "Creality.json"));
                auto read_before = [&](const std::string& p) {
                    const auto old_file = baseline / "Creality" / fs::u8path(p);
                    return fs::exists(old_file) ? read_file(old_file) : read_vendor(p);
                };
                const auto before_owned = native::model_owned_paths(before_index, read_before, "Creality K3");
                const auto migration = native::plan(actual, before_index, before_owned, read_before);
                check(migration.remove.size() == 43, "Old K3 migration must remove exactly 43 obsolete templates");
                check(!before_owned.count("machine/fdm_creality_common.json"), "Shared machine template must survive migration");
                std::cout << "Legacy bundled K3 migration passed (43 obsolete templates)\n";
            }
            std::cout << "Real F039 integration passed (171 profiles, all four nozzles)\n";
        }
        fs::remove_all(temporary);
        std::cout << "Native package validation, ownership and rollback tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        fs::remove_all(temporary);
        return 1;
    }
}
