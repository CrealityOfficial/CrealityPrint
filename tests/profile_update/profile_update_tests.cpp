#include "slic3r/GUI/ProfileUpdatePolicy.hpp"
#include "slic3r/GUI/ProfilePackageIO.hpp"
#include <cstdlib>
#include <iostream>
#include <set>

using namespace Slic3r::GUI::ProfileUpdatePolicy;
using nlohmann::json;

static void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

static json printer(const std::string& name, const std::string& version, json nozzles)
{
    return {{"name", name}, {"showVersion", version}, {"nozzleDiameter", std::move(nozzles)}};
}

static std::set<std::string> pending(const json& remote, const json& receipts,
                                     const std::set<std::string>& files)
{
    const auto local = installed_versions(receipts);
    std::set<std::string> result;
    for (const auto& entry : select_packages(remote)) {
        const auto found = local.find(entry.first);
        if (needs_update(files.count(entry.first) != 0, found == local.end() ? "" : found->second,
                         entry.second.value("showVersion", std::string())))
            result.insert(entry.first);
    }
    return result;
}

static std::set<std::string> automatic_pending(const json& remote,
                                               const std::set<std::string>& files,
                                               const std::set<std::string>& added)
{
    std::set<std::string> result;
    for (const auto& entry : select_automatic_packages(remote, added)) {
        if (needs_install(files.count(entry.first) != 0,
                          entry.second.value("showVersion", std::string())))
            result.insert(entry.first);
    }
    return result;
}

int main()
{
    auto bundle = printer("K3", "V2.0.19", {"0.4", "0.4", "0.4", "0.4"});
    bundle["isMultiConfigInOne"] = true;
    require(package_nozzle_sizes(bundle).empty(), "Repeated toolheads are not distinct sizes");
    bundle["includedNozzleDiameters"] = {"0.8", "0.4", "0.2", "0.6", "0.4"};
    require(package_nozzle_sizes(bundle) == "0.2 / 0.4 / 0.6 / 0.8", "List each supported size once");
    require(package_nozzle_sizes(printer("SPARKX i8", "V3.14.3", {"0.4"})).empty(), "Keep single nozzle title");
    require(should_follow_bed_default(1, 4, "1", 1), "A remembered old default follows the updated model");
    require(should_follow_bed_default(1, 4, "", 1), "An unset preference follows the updated model");
    require(should_follow_bed_default(1, 4, "1", std::nullopt), "An inactive nozzle follows its old default");
    require(!should_follow_bed_default(1, 4, "3", std::nullopt), "Preserve a different saved bed");
    require(!should_follow_bed_default(1, 4, "1", 3), "Preserve the active project's bed");
    require(!should_follow_bed_default(4, 4, "1", 1), "A later update must keep a manual selection");

    const auto policy_directory = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
        "resources/printers/preset_policy";
    const auto require_multi = Slic3r::GUI::ProfilePackageIO::multi_config_required_models(policy_directory);
    auto old_package = printer("K3", "V9.0.0", {"0.4", "0.4"});
    old_package["printerIntName"] = "F039";
    auto combined = printer("K3", "V2.0.0", {"0.8", "0.8"});
    combined["printerIntName"] = "F039";
    combined["isMultiConfigInOne"] = true;
    combined["zipUrl"] = "combined.zip";
    old_package["zipUrl"] = "old.zip";
    old_package["seriesId"] = 10;
    auto unrestricted = printer("K1", "V1.0.0", {"0.4"});
    unrestricted["printerIntName"] = "F001";
    json rejected = json::array({old_package});
    for (const auto& flag : json::array({false, nullptr, "true", 1})) {
        auto invalid = old_package;
        invalid["isMultiConfigInOne"] = flag;
        rejected.push_back(invalid);
    }
    for (bool legacy_first : {true, false}) {
        auto catalog = rejected;
        catalog.insert(legacy_first ? catalog.end() : catalog.begin(), combined);
        catalog.push_back(unrestricted);
        filter_preset_packages(catalog, require_multi);
        require(catalog == json::array({combined, unrestricted}), "Filter F039 before the standard nozzle preference");
        require(select_added_updates(catalog, {"Creality K3"}, {}, {}).at("Creality K3") == combined,
                "The combined package is the only eligible update");
    }
    auto no_download = combined;
    no_download["zipUrl"] = "";
    rejected.push_back(no_download);
    const json bundled = {{"printerList", json::array({old_package})},
                          {"series", json::array({{{"id", 10}, {"name", "Flagship"}}})}};
    json picker = {{"printerList", rejected}, {"series", json::array()}};
    for (int refresh = 0; refresh < 2; ++refresh) {
        filter_preset_packages(picker["printerList"], require_multi);
        restore_bundled_printers(picker, bundled, require_multi);
        require(picker["printerList"].size() == 1 && picker["printerList"][0]["printerIntName"] == "F039" &&
                picker["printerList"][0]["zipUrl"] == "" && picker["series"].size() == 1,
                "Keep one bundled printer and its series across catalog refreshes");
    }
    auto candidates = picker["printerList"];
    filter_preset_packages(candidates, require_multi);
    require(candidates.empty(), "Local visibility must not trigger a download");
    picker["printerList"] = json::array({combined});
    restore_bundled_printers(picker, bundled, require_multi);
    require(picker["printerList"] == json::array({combined}), "Prefer the compatible cloud package once published");

    filter_preset_packages(rejected, require_multi);
    require(rejected.empty(), "Old F039 packages alone must not offer an update");
    require(installed_versions(json::array({old_package})).at("Creality K3") == "V9.0.0",
            "Older receipts still report the installed version");

    const json whole_model = json::array({printer("K3", "V2.0.2", {"0.8"})});
    require(select_automatic_packages(whole_model, {"Creality K3 0.4 nozzle"}, {"Creality K3"}).empty(),
            "Any added K3 nozzle must prevent silent whole-model replacement");
    require(select_automatic_packages(whole_model, {}, {"Creality K3"}).size() == 1,
            "Unadded native models can still be installed");
    require(needs_native_update(true, "", "new.zip"), "Bundled native profiles need an initial receipt");
    require(!needs_native_update(true, "same.zip", "same.zip"), "Same native package must not prompt repeatedly");
    require(needs_native_update(true, "old.zip", "new.zip"), "New package identity must update despite display version reset");
    require(needs_native_update(false, "same.zip", "same.zip"), "Missing machine file must be repairable");
    require(!needs_native_update(true, "old.zip", ""), "Missing package URL cannot establish an update");
    require(!belongs_to_model("Creality K3 Max 0.4 nozzle", "Creality K3") &&
            belongs_to_model("Creality K3 0.4 nozzle", "Creality K3"), "Native nozzle names must be recognized");

    const auto k3 = printer("K3", "V3.10.0", {"0.4", "0.4", "0.4"});
    // A restricted catalog can contain only K2 Plus even though all three
    // machines appear in the printer selector. Installed versions are local.
    const std::set<std::string> visible{
        local_profile_name("Creality K2 Plus 0.4 nozzle", "Creality K2 Plus", "0.4", 1),
        local_profile_name("Creality K3 0.4 nozzle", "Creality K3", "0.4", 4),
        local_profile_name("Creality K3 0.8 nozzle", "Creality K3", "0.8", 4),
        local_profile_name("SPARKX i8 0.4 nozzle", "SPARKX i8", "0.4", 1)};
    require(local_profile_name("Creality Sermoon D3 Pro 0.4 nozzle", "Creality Sermoon D3 Pro", "0.4", 2) ==
            "Creality Sermoon D3 Pro 0.4 nozzle", "The legacy D3 Pro retains its nozzle-specific package");
    auto k2_package = printer("K2 Plus", "V3.28.0", {"0.4"});
    k2_package["index"] = 0;
    auto other_package = printer("K1", "V3.10.0", {"0.4"});
    other_package["index"] = 1;
    const Versions installed{{"Creality K2 Plus 0.4 nozzle", "V3.27.0"}, {"Creality K3", "V3.6.1"}};
    const auto rows = added_preset_rows(json::array({k2_package, other_package}), visible, installed, visible);
    require(rows.size() == 3 && rows[0]["profileName"] == "Creality K2 Plus 0.4 nozzle" &&
            rows[0].at("index") == 0 && rows[0].at("hasUpdate") == true, "Only an added, published package can update");
    require(rows[1]["profileName"] == "Creality K3" && rows[1]["currentVersion"] == "V3.6.1" &&
            !rows[1].contains("index") && rows[1]["hasUpdate"] == false, "An unpublished printer retains its local version");
    require(rows[2]["profileName"] == "SPARKX i8 0.4 nozzle" && rows[2]["currentVersion"] == "" &&
            !rows[2].contains("index") && rows[2]["hasUpdate"] == false, "A missing receipt must not hide an added printer");
    require(added_preset_rows(json::array(), visible, installed, {}).size() == 3 &&
            added_preset_rows(json::array({k2_package}), {}, installed, visible).empty(), "All follows local additions alone");

    auto published = k3;
    published["index"] = 1;
    const auto published_rows = added_preset_rows(json::array({k2_package, published}), visible, installed, visible);
    require(published_rows.size() == 3 && published_rows[1].at("index") == 1 && published_rows[1].at("hasUpdate") == true,
            "Publishing the shared K3 package must enable one update for its existing local row");

    const json allowed = json::array({k3});
    const json empty = json::array();
    const std::set<std::string> beta_files{"Creality K3"};

    require(pending(empty, empty, beta_files).empty(), "Hidden K3 must not be installed from local remnants");
    require(pending(allowed, empty, beta_files) == beta_files,
            "Opening the whitelist must repair beta files without a version receipt");
    require(pending(allowed, empty, {}).size() == 1, "A fresh installation must download the package");
    require(pending(allowed, empty, beta_files) == beta_files,
            "A failed installation without a receipt must remain retryable");
    require(pending(allowed, allowed, beta_files).empty(), "A successful install must not download repeatedly");
    require(pending(allowed, allowed, {}).size() == 1, "A receipt alone does not prove the machine file exists");

    require(needs_update(true, "V3.9.0", "V3.10.0"), "Compare numeric versions, not strings");
    require(!needs_update(true, "V3.10.0", "V3.9.0"), "Preserve a newer beta package");
    require(!needs_update(true, "v3.10.0", "3.10.0"), "Version prefixes do not change equality");
    require(needs_update(true, "3.10.0-beta.1", "V3.10.0"), "Promote prerelease to the matching release");
    require(needs_update(true, "invalid", "V3.10.0"), "Repair an unknown local version");
    require(!needs_update(true, "V3.9.0", "invalid"), "Do not install an invalid remote version");
    require(!needs_update(false, "", ""), "Missing remote metadata cannot establish an update");

    // A 0.6 alias and a 0.4 package both write Creality K3.json. Select the
    // standard package before deciding whether it is newer than the receipt.
    const auto alias = printer("Creality K3", "V3.99.0", {"0.6", "0.6", "0.6"});
    const json aliases = json::array({alias, k3});
    require(select_packages(aliases).size() == 1, "Shared profiles must be deduplicated");
    require(select_packages(aliases).at("Creality K3")["showVersion"] == "V3.10.0",
            "The standard package must win over a newer nozzle alias");
    require(pending(aliases, allowed, beta_files).empty(), "Alias versions must not cause repeated downloads");
    require(installed_versions(aliases).at("Creality K3") == "V3.10.0", "Receipts use the same alias selection");
    require(select_packages(json::array({k3, alias})).at("Creality K3")["showVersion"] == "V3.10.0",
            "Alias selection must not depend on response order");

    require(profile_name(printer("Sermoon D3 Pro", "V3.1.0", {"0.4", "0.4"})) ==
            "Creality Sermoon D3 Pro 0.4 nozzle", "Keep the legacy D3 Pro filename");
    require(profile_name(printer("SPARKX i7", "V3.1.0", {"0.4"})) == "SPARKX i7 0.4 nozzle",
            "Do not add a Creality prefix to SPARKX");
    require(select_packages(json::array({printer("K1", "V3.1.0", {"0.4"}),
                                         printer("K1", "V3.1.0", {"0.6"})})).size() == 2,
            "Separate single-extruder nozzle profiles must remain separate");
    require(select_packages(json::array({nullptr, json::object(), printer("K3", "V3.1.0", {})})).empty(),
            "Malformed catalog rows must not produce filenames");

    // Guide installation must leave added profiles pending for confirmation, including
    // migrated beta files without receipts and aliases of shared nozzle profiles.
    const auto k1 = printer("K1", "V3.10.0", {"0.4"});
    const json mixed = json::array({alias, k3, k1});
    const std::set<std::string> k1_name{"Creality K1 0.4 nozzle"};
    require(automatic_pending(mixed, beta_files, beta_files) == k1_name,
            "Only unadded printers may be automatically installed in a mixed catalogue");
    require(automatic_pending(allowed, beta_files, beta_files).empty() &&
            pending(allowed, empty, beta_files) == beta_files,
            "An added beta printer without a receipt must still be eligible for a tip, not auto repair");
    require(automatic_pending(allowed, {}, beta_files).empty() &&
            pending(allowed, empty, {}) == beta_files,
            "A missing file must not bypass confirmation for an added printer");
    const json old_receipt = json::array({printer("K3", "V3.9.0", {"0.4", "0.4", "0.4"})});
    require(automatic_pending(allowed, beta_files, beta_files).empty() &&
            pending(allowed, old_receipt, beta_files) == beta_files,
            "An added printer with an older version must be prompted, not automatically updated");
    require(automatic_pending(allowed, beta_files, {}).empty() &&
            pending(allowed, empty, beta_files) == beta_files &&
            pending(allowed, old_receipt, beta_files) == beta_files,
            "Existing unadded files must not be auto-repaired or upgraded even when a version is missing or old");
    require(automatic_pending(allowed, {}, {}) == beta_files,
            "The guide must still install missing unadded printer files");
    require(!needs_install(true, "V3.10.0") && needs_install(false, "V3.10.0"),
            "Only missing files qualify for automatic installation");
    require(!needs_install(false, "invalid"),
            "Invalid remote versions must not authorize automatic installation");
    const json single_nozzles = json::array({k1, printer("K1", "V3.10.0", {"0.6"})});
    require(automatic_pending(single_nozzles, {}, k1_name) ==
                std::set<std::string>{"Creality K1 0.6 nozzle"},
            "An added independent nozzle must not block automatic installation of another nozzle");
    require(automatic_pending(mixed, beta_files, {}) == k1_name,
            "Removing an added printer must not permit replacement of its existing file");

    // A later check uses current visibility even if an earlier check found work.
    require(pending(allowed, empty, beta_files).size() == 1 && pending(empty, empty, beta_files).empty(),
            "Do not retain a pending package after whitelist removal");
    // The native tip updates added profiles only, preserving catalog metadata
    // for the completion dialog instead of reconstructing release notes.
    json described = k3;
    described["zipUrl"] = "https://example.invalid/k3.zip";
    described["descriptionI18n"] = "New material\nAdjusted speed < 100";
    const auto direct = select_added_updates(json::array({alias, described, k1}), beta_files,
                                             installed_versions(old_receipt), beta_files);
    require(direct.size() == 1 && direct.count("Creality K3") == 1,
            "A click must not install unadded printers or duplicate multi-nozzle aliases");
    require(direct.at("Creality K3")["zipUrl"] == described["zipUrl"] &&
            release_notes(direct.at("Creality K3")) == described["descriptionI18n"],
            "Keep the selected package URL and exact release notes for the actual install");
    require(select_added_updates(allowed, beta_files, installed_versions(allowed), beta_files).empty(),
            "A repeated click must not reinstall an already updated profile");
    require(select_added_updates(allowed, beta_files, {{"Creality K3", "V3.99.0"}}, beta_files).empty(),
            "A download must not downgrade a newer version installed in the meantime");
    require(select_added_updates(allowed, {}, {}, beta_files).empty(),
            "A removed printer must not be installed when download completes");
    require(select_added_updates(empty, beta_files, {}, beta_files).empty(),
            "A stale tip cannot authorize a profile missing from the fresh catalog");
    require(select_added_updates(allowed, beta_files, installed_versions(allowed), {}).size() == 1,
            "An added profile with a missing file must remain repairable");
    require(release_notes(json::object()).empty() && release_notes({{"descriptionI18n", nullptr}}).empty(),
            "Missing release notes must use the UI placeholder, not fabricated text");
    require(release_notes({{"descriptionI18n", 42}}).empty(),
            "Malformed release notes must not break an otherwise valid update");
    // Only dismissed model/version pairs are suppressed; round-tripping models
    // a restart without requiring any GUI or application settings singleton.
    auto model_a = printer("K2 Plus", "V2.1.0", {"0.4"});
    auto model_b = printer("SPARKX i8", "V3.8.2", {"0.4"});
    const auto name_a = profile_name(model_a);
    const auto name_b = profile_name(model_b);
    const int64_t now = 1800000000;
    json snoozes = json::object();
    snooze(snoozes, "region/user", json::array({model_a, model_b}), now);
    snoozes = json::parse(snoozes.dump());
    require(is_snoozed(snoozes, "region/user", name_a, "V2.1.0", now + 60), "Explicit reminder survives restart");
    auto legacy_snoozes = snoozes;
    legacy_snoozes["region/user"][name_a].erase("explicit");
    require(!is_snoozed(legacy_snoozes, "region/user", name_a, "V2.1.0", now + 60),
            "Legacy X/Escape records must not suppress the next startup");
    require(is_snoozed(legacy_snoozes, "region/user", name_b, "V3.8.2", now + 60),
            "An explicit reminder for another printer remains effective");
    require(is_snoozed(snoozes, "region/user", name_b, "V3.8.2", now + 86399), "Both shown printers are snoozed for 24 hours");
    require(!is_snoozed(snoozes, "region/user", name_a, "V2.1.0", now + 86400), "Snooze expires at 24 hours");
    require(!is_snoozed(snoozes, "region/user", name_a, "V2.1.1", now + 60), "A newer version can notify immediately");
    require(!is_snoozed(snoozes, "other/user", name_a, "V2.1.0", now + 60), "Account/region snoozes are isolated");
    require(!is_snoozed(snoozes, "region/user", "unadded", "V2.1.0", now + 60), "Do not suppress unrelated models");
    require(!is_snoozed(json::array(), "region/user", name_a, "V2.1.0", now), "Corrupt snooze data is ignored");
    require(!is_snoozed(snoozes, "region/user", name_a, "V2.1.0", now - 100), "Clock rollback cannot suppress indefinitely");
    const auto two_models = json::array({model_a, model_b, printer("K1", "V9.0.0", {"0.4"})});
    const std::set<std::string> only_added = {name_a, name_b};
    require(select_added_updates(two_models, only_added, {}, {}).size() == 2, "Only the two added models appear in the dialog");
    require(select_added_updates(two_models, only_added, {{name_a, "V2.1.0"}}, {name_a}).size() == 1,
            "An up-to-date added model is not displayed or updated");
    std::cout << "Profile update policy tests passed\n";
}
