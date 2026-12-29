#include <catch2/catch.hpp>

#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PresetConfigCache.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

namespace {

class TemporaryDirectory
{
public:
    TemporaryDirectory()
        : path(boost::filesystem::temp_directory_path() /
               boost::filesystem::unique_path("creality-preset-cache-test-%%%%-%%%%"))
    {
        boost::filesystem::create_directories(path);
    }

    ~TemporaryDirectory()
    {
        boost::system::error_code ignored;
        boost::filesystem::remove_all(path, ignored);
    }

    boost::filesystem::path path;
};

void write_source_file(const boost::filesystem::path& path, const std::string& contents)
{
    boost::filesystem::create_directories(path.parent_path());
    boost::nowide::ofstream stream(path.string(), std::ios::binary | std::ios::trunc);
    stream << contents;
}

} // namespace

TEST_CASE("System preset parsed config cache persists and invalidates changed manifests and presets", "[PresetConfigCache]")
{
    TemporaryDirectory temporary;
    const boost::filesystem::path source_root = temporary.path / "system" / "Creality";
    const boost::filesystem::path cache_root = temporary.path / "cache";
    const std::string relative_path = "process/test.json";
    const boost::filesystem::path vendor_manifest = source_root.parent_path() / "Creality.json";
    write_source_file(vendor_manifest, "{\"version\":\"1.0.0\"}");
    write_source_file(source_root / relative_path, "{\"name\":\"test\"}");

    Slic3r::DynamicPrintConfig original;
    original.set("layer_height", 0.2, true);
    const std::map<std::string, std::string> metadata{{"name", "test"}, {"inherits", "base"}};
    const std::vector<std::string> unrecognized{"future_key"};

    {
        Slic3r::PresetConfigCache cache(source_root, "Creality",
            Slic3r::ForwardCompatibilitySubstitutionRule::EnableSilent, true, cache_root);
        cache.store(relative_path, original, metadata, unrecognized);
        cache.save();
        REQUIRE(cache.hits() == 0);
    }

    {
        Slic3r::PresetConfigCache cache(source_root, "Creality",
            Slic3r::ForwardCompatibilitySubstitutionRule::EnableSilent, true, cache_root);
        Slic3r::DynamicPrintConfig loaded;
        std::map<std::string, std::string> loaded_metadata;
        std::vector<std::string> loaded_unrecognized;
        REQUIRE(cache.load(relative_path, loaded, loaded_metadata, loaded_unrecognized));
        REQUIRE(loaded == original);
        REQUIRE(loaded_metadata == metadata);
        REQUIRE(loaded_unrecognized == unrecognized);
        REQUIRE(cache.hits() == 1);
    }

    SECTION("The vendor manifest changes") {
        write_source_file(vendor_manifest, "{\"version\":\"2.0.0 changed\"}");
    }
    SECTION("A nested preset changes size") {
        write_source_file(source_root / relative_path, "{\"name\":\"changed\"}");
    }
    SECTION("A nested preset changes timestamp without changing size") {
        const auto file = source_root / relative_path;
        boost::filesystem::last_write_time(file, boost::filesystem::last_write_time(file) + 60);
    }
    SECTION("A nested preset is removed") {
        REQUIRE(boost::filesystem::remove(source_root / relative_path));
    }

    {
        Slic3r::PresetConfigCache cache(source_root, "Creality",
            Slic3r::ForwardCompatibilitySubstitutionRule::EnableSilent, true, cache_root);
        Slic3r::DynamicPrintConfig loaded;
        std::map<std::string, std::string> loaded_metadata;
        std::vector<std::string> loaded_unrecognized;
        REQUIRE_FALSE(cache.load(relative_path, loaded, loaded_metadata, loaded_unrecognized));
        REQUIRE(cache.misses() == 1);
    }
}

TEST_CASE("Creality system filament packages leave slot colours unchanged", "[PresetBundle][19154]")
{
    using namespace Slic3r;
    TemporaryDirectory temporary;
    const std::string vendor = GENERATE(std::string("Creality"), std::string("Other"));
    const bool load_system = GENERATE(true, false);
    const auto flags = load_system ? PresetBundle::LoadSystem : PresetBundle::LoadFilamentOnly;
    const bool expect_slot_colour = load_system && vendor == "Creality";
    CAPTURE(vendor, load_system);

    write_source_file(temporary.path / (vendor + ".json"), R"({
        "version":"1.0.0", "filament_list":[
            {"name":"Base", "sub_path":"filament/base.json"},
            {"name":"New PLA", "sub_path":"filament/new.json"},
            {"name":"White PLA", "sub_path":"filament/white.json"}]})");
    const auto dir = temporary.path / vendor / "filament";
    write_source_file(dir / "base.json", R"({"name":"Base", "type":"filament", "from":"system",
        "instantiation":"false", "default_filament_colour":["#45AB67"], "nozzle_temperature":["215"]})");
    write_source_file(dir / "new.json", R"({"name":"New PLA", "type":"filament", "from":"system",
        "instantiation":"true", "inherits":"Base", "filament_id":"90100"})");
    write_source_file(dir / "white.json", R"({"name":"White PLA", "type":"filament", "from":"system",
        "instantiation":"true", "inherits":"Base", "filament_id":"90101", "default_filament_colour":["#FFFFFF"]})");

    PresetBundle bundle;
    bundle.set_is_validation_mode(true);
    bundle.load_vendor_configs_from_json(temporary.path.string(), vendor, flags,
                                         ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    const auto* inherited = bundle.filaments.find_preset("New PLA", false);
    const auto* direct = bundle.filaments.find_preset("White PLA", false);
    REQUIRE(inherited != nullptr);
    REQUIRE(direct != nullptr);
    CHECK(inherited->config.opt_string("default_filament_colour", 0u) == (expect_slot_colour ? "" : "#45AB67"));
    CHECK(direct->config.opt_string("default_filament_colour", 0u) == (expect_slot_colour ? "" : "#FFFFFF"));
    CHECK(direct->config.opt_int("nozzle_temperature", 0u) == 215);
}
