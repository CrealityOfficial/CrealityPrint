#include <catch2/catch.hpp>

#include "libslic3r/ColorDecomposeKM.hpp"
#include "libslic3r/ColorDecomposeRecipe.hpp"
#include "libslic3r/filament_mixer.h"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/BaseColorSpectraCache.hpp"
#include "cr_km_recipe.h"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <iomanip>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Slic3r;
namespace Cache = Slic3r::GUI::BaseColorSpectraCache;

namespace {
using Json = nlohmann::json;

Json read_json(const boost::filesystem::path& path)
{
    boost::nowide::ifstream stream(path.string());
    if (!stream) throw std::runtime_error("Cannot read test spectrum catalog");
    return Json::parse(stream);
}

void write_json(const boost::filesystem::path& path, const Json& value)
{
    boost::filesystem::create_directories(path.parent_path());
    boost::nowide::ofstream stream(path.string(), std::ios::binary | std::ios::trunc);
    stream << value.dump(2) << '\n';
    if (!stream) throw std::runtime_error("Cannot write test spectrum catalog");
}

std::string read_bytes(const boost::filesystem::path& path)
{
    boost::nowide::ifstream stream(path.string(), std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

ReflectanceSpectrum spectrum_of(const Json& entry)
{
    ReflectanceSpectrum spectrum{};
    REQUIRE(entry.at("spectrum").size() == spectrum.size());
    for (size_t i = 0; i < spectrum.size(); ++i)
        spectrum[i] = entry.at("spectrum")[i].get<double>();
    return spectrum;
}

std::string expected_hex(const Json& entry)
{
    return rgb_to_hex(lab_to_srgb(xyz_to_lab(reflectance_to_xyz(spectrum_of(entry)))));
}

Json& find_base(Json& root, const char* material, const char* mode, const char* base)
{
    auto& entries = root.at("entries");
    const auto found = std::find_if(entries.begin(), entries.end(), [&](const Json& entry) {
        return entry.value("material", "") == material && entry.value("mode", "") == mode &&
               entry.value("base_color", "") == base;
    });
    if (found == entries.end()) throw std::runtime_error("Missing test base spectrum");
    return *found;
}

struct ScopedSpectraCache {
    const std::string old_resources = resources_dir();
    const std::string old_data = data_dir();
    const boost::filesystem::path root = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("base-spectra-cache-%%%%-%%%%-%%%%");
    const boost::filesystem::path resources = root / "resources";
    const boost::filesystem::path data = root / "data";
    Json bundled;

    ScopedSpectraCache()
    {
        const auto project_resources = boost::filesystem::path(TEST_DATA_DIR)
            .parent_path().parent_path() / "resources";
        bundled = read_json(project_resources / "filament_mixing" / "base_color_spectra.json");
        write_json(bundled_file(), bundled);
        const char* measured_filename = "translucent_measured_recipes.json";
        write_json(resources / "filament_mixing" / measured_filename,
                   read_json(project_resources / "filament_mixing" / measured_filename));
        write_json(palette_file(), read_json(project_resources / "profiles" / "Creality" /
                                            "filament" / "filaments_color.json"));
        set_resources_dir(resources.string());
        set_data_dir(data.string(), true);
        BaseColorSpectra::invalidate();
        cr_close_set_resources_dir(resources.string().c_str());
    }
    ~ScopedSpectraCache()
    {
        set_resources_dir(old_resources);
        set_data_dir(old_data, true);
        BaseColorSpectra::invalidate();
        cr_close_set_resources_dir(old_resources.empty() ? nullptr : old_resources.c_str());
        boost::system::error_code error;
        boost::filesystem::remove_all(root, error);
    }
    boost::filesystem::path bundled_file() const
    { return resources / "filament_mixing" / "base_color_spectra.json"; }
    boost::filesystem::path cache_file() const
    { return data / "filament_mixing" / "base_color_spectra.json"; }

    boost::filesystem::path palette_file() const
    { return resources / "profiles" / "Creality" / "filament" / "filaments_color.json"; }

    Json legacy_network_cache() const
    {
        Json result = bundled;
        result["source"] = "official/materialList";
        result["entries"] = Json::array();
        result.erase("additional_materials");
        for (const auto& entry : bundled.at("entries")) {
            if (entry.value("material", "") != "Hyper PLA") continue;
            Json legacy = entry;
            legacy["filament_id"] = legacy.at("sku");
            legacy.erase("sku");
            legacy.erase("library_id");
            legacy["official_hex"] = "#FFFFFF";
            legacy["HEX"] = "#000000";
            // A measured network spectrum intentionally differs from the bundle.
            // Migration must preserve it instead of restoring bundled samples.
            auto values = legacy["spectrum"].get<std::vector<double>>();
            for (double& value : values) value = 0.8 * value + 1.0;
            legacy["spectrum"] = values;
            result["entries"].push_back(std::move(legacy));
        }
        return result;
    }
};

void check_hex_fields(const Json& catalog)
{
    for (const Json& entry : catalog.at("entries")) {
        CAPTURE(entry.at("material"), entry.at("mode"), entry.at("base_color"));
        CHECK_FALSE(entry.contains("official_hex"));
        REQUIRE(entry.contains("HEX"));
        CHECK(entry.at("HEX").get<std::string>() == expected_hex(entry));
    }
}

void check_translucent_metadata(Json catalog)
{
    const std::array<const char*, 4> names = {"Cyan", "Magenta", "Yellow", "White"};
    const std::array<const char*, 4> skus = {"3301011399", "3301011400", "3301011398", "3301011397"};
    const std::array<double, 4> tds = {6.0, 6.0, 9.0, 14.0};
    for (size_t i = 0; i < names.size(); ++i) {
        const auto& entry = find_base(catalog, "Hyper PLA Translucent", "CMYW", names[i]);
        CAPTURE(names[i]);
        CHECK(entry.at("sku").get<std::string>() == skus[i]);
        CHECK_FALSE(entry.contains("filament_id"));
        CHECK(entry.at("td").get<double>() == tds[i]);
    }
}

#ifdef _WIN32
void check_closed_recipe_reload(const std::string& expected)
{
    CHECK(std::string(cr_close_get_base_official_hex(1, "Hyper PLA", "Cyan")) == expected);
    const std::string display = BaseColorSpectra::display_color_hex(expected, "Hyper PLA");
    ColorDecomposeRgb target{};
    REQUIRE(color_decompose_hex_to_rgb(display, target));
    const auto recipe = lookup_standard_recipe(target, ColorDecomposeRecipeMode::CMYW, "Hyper PLA");
    REQUIRE(recipe.valid);
    CHECK(recipe.matched_color_hex == display);
    CHECK(recipe_prediction_color_hex(recipe, "Hyper PLA") == expected);
    REQUIRE(recipe.components.size() == 1);
    CHECK(recipe.components.front().base_color == "Cyan");
    CHECK(recipe.components.front().ratio == 100);
    CHECK(recipe.components.front().color_hex == display);
}
#endif

Json material_response(Json catalog)
{
    Json response = {{"data", Json::array()}};
    const std::array<std::array<const char*, 3>, 5> sources{{
        {{"Blue", "CMYW", "Cyan"}}, {{"Viva Magenta", "CMYW", "Magenta"}},
        {{"Yellow", "CMYW", "Yellow"}}, {{"White", "CMYW", "White"}},
        {{"Red", "RYBW", "Red"}}
    }};
    for (size_t i = 0; i < sources.size(); ++i) {
        const auto& source = sources[i];
        const auto& entry = find_base(catalog, "Hyper PLA", source[1], source[2]);
        const std::string id = "test-" + std::to_string(i);
        std::ostringstream data;
        data << id << ',' << source[0] << ",1,0,0,0" << std::setprecision(17);
        for (double value : spectrum_of(entry)) data << ',' << value;
        response["data"].push_back({{"id", id}, {"name", "Hyper PLA"},
                                    {"colorEn", source[0]}, {"mixData", data.str()}});
    }
    return response;
}

Json official_palette_row(const char* color_name)
{
    return {{"id", "01001"}, {"name", "Hyper PLA"}, {"colorEn", color_name},
            {"colors", Json::array({"#112233FF"})}, {"mixData", ""},
            {"mixSpecialAttr", "None"}, {"untouched", "metadata"}};
}


Json translucent_palette_row(const char* color_name)
{
    Json row = official_palette_row(color_name);
    row["id"] = "01007";
    row["name"] = "Hyper PLA-Translucent";
    row["mixSpecialAttr"] = "Semi-transparent";
    return row;
}

const Json& find_sku(const Json& catalog, const char* library, const char* sku)
{
    for (const char* collection : {"entries", "additional_materials"}) {
        if (!catalog.contains(collection)) continue;
        for (const Json& entry : catalog.at(collection))
            if (entry.value("library_id", "") == library && entry.value("sku", "") == sku)
                return entry;
    }
    throw std::runtime_error("Missing test material SKU");
}

void replace_sku_spectrum(Json& catalog, const char* sku, double reflectance)
{
    for (const char* collection : {"entries", "additional_materials"}) {
        if (!catalog.contains(collection)) continue;
        for (Json& entry : catalog[collection]) {
            if (entry.value("sku", "") != sku) continue;
            entry["spectrum"] = std::vector<double>(KM_SPECTRUM_POINTS, reflectance);
            // Resolution must derive HEX from the measurement, not trust this stale field.
            entry["HEX"] = "#010203";
        }
    }
}
} // namespace

TEST_CASE("base spectrum cache migrates legacy HEX while preserving network measurements",
          "[DoubleWall][BaseColorSpectraCache]")
{
    ScopedSpectraCache fixture;
    auto legacy = fixture.legacy_network_cache();
    REQUIRE(legacy.at("entries").size() == 8);
    write_json(fixture.cache_file(), legacy);
    REQUIRE(Cache::initialize());
    auto migrated = read_json(fixture.cache_file());
    REQUIRE(migrated.at("entries").size() == 12);
    CHECK(migrated.at("source") == "official/materialList");
    for (const auto& original : legacy.at("entries")) {
        const std::string mode = original.at("mode").get<std::string>();
        const std::string name = original.at("base_color").get<std::string>();
        const auto& updated = find_base(migrated, "Hyper PLA", mode.c_str(), name.c_str());
        CHECK(updated.at("spectrum") == original.at("spectrum"));
    }
    check_hex_fields(migrated);
    check_translucent_metadata(migrated);

    // Existing Translucent records must also receive current bundled TD/SKU.
    for (auto& entry : migrated["entries"]) {
        if (entry.value("material", "") != "Hyper PLA Translucent") continue;
        entry["td"] = 9.0;
        entry["filament_id"] = "legacy-id";
        entry["sku"] = "legacy-id";
        entry["official_hex"] = "#FFFFFF";
        entry.erase("HEX");
    }
    write_json(fixture.cache_file(), migrated);
    REQUIRE(Cache::initialize());
    migrated = read_json(fixture.cache_file());
    check_hex_fields(migrated);
    check_translucent_metadata(migrated);
    const std::string once = read_bytes(fixture.cache_file());
    REQUIRE(Cache::initialize());
    CHECK(read_bytes(fixture.cache_file()) == once);
}

TEST_CASE("same-path spectrum cache changes refresh local and closed-library readers",
          "[DoubleWall][BaseColorSpectraCache]")
{
    ScopedSpectraCache fixture;
    auto cache = fixture.legacy_network_cache();
    auto& cyan = find_base(cache, "Hyper PLA", "CMYW", "Cyan");
    cyan["spectrum"] = std::vector<double>(KM_SPECTRUM_POINTS, 12.0);
    const std::string first_hex = expected_hex(cyan);
    write_json(fixture.cache_file(), cache);
    REQUIRE(Cache::initialize());
    ReflectanceSpectrum actual{};
    REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(first_hex, actual));
    CHECK(actual == spectrum_of(cyan));
#ifdef _WIN32
    check_closed_recipe_reload(first_hex);
#endif

    cyan["spectrum"] = std::vector<double>(KM_SPECTRUM_POINTS, 75.0);
    const std::string next_hex = expected_hex(cyan);
    REQUIRE(next_hex != first_hex);
    // Deliberately keep both legacy color fields stale at the same pathname.
    write_json(fixture.cache_file(), cache);
    REQUIRE(Cache::initialize());
    REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(next_hex, actual));
    CHECK(actual == spectrum_of(cyan));
    CHECK_FALSE(BaseColorSpectra::lookup_spectrum_by_color(first_hex, actual));
#ifdef _WIN32
    check_closed_recipe_reload(next_hex);
#endif
    check_hex_fields(read_json(fixture.cache_file()));
}

TEST_CASE("legacy spectrum HEX migrates even when bundled resources are unavailable",
          "[DoubleWall][BaseColorSpectraCache]")
{
    ScopedSpectraCache fixture;
    auto legacy = fixture.legacy_network_cache();
    // The old identity namespace must not become a permanent supplier SKU
    // while the reference catalog is temporarily unavailable.
    for (size_t i = 0; i < legacy.at("entries").size(); ++i)
        legacy["entries"][i]["filament_id"] = "legacy-id-" + std::to_string(i);
    write_json(fixture.cache_file(), legacy);
    REQUIRE(boost::filesystem::remove(fixture.bundled_file()));
    REQUIRE(Cache::initialize());
    const auto migrated = read_json(fixture.cache_file());
    REQUIRE(migrated.at("entries").size() == 8);
    CHECK(migrated.at("source") == legacy.at("source"));
    for (size_t i = 0; i < 8; ++i) {
        const auto& entry = migrated.at("entries")[i];
        CHECK(entry.at("spectrum") == legacy.at("entries")[i].at("spectrum"));
        CHECK_FALSE(entry.contains("sku"));
        CHECK(entry.at("filament_id") == legacy.at("entries")[i].at("filament_id"));
    }
    check_hex_fields(migrated);

    // Restoring the bundle upgrades identities by role without replacing
    // independently refreshed network measurements with bundled spectra.
    write_json(fixture.bundled_file(), fixture.bundled);
    REQUIRE(Cache::initialize());
    auto upgraded = read_json(fixture.cache_file());
    REQUIRE(upgraded.at("entries").size() == 12);
    for (const auto& original : legacy.at("entries")) {
        const std::string mode = original.at("mode").get<std::string>();
        const std::string base = original.at("base_color").get<std::string>();
        const auto& entry = find_base(upgraded, "Hyper PLA", mode.c_str(), base.c_str());
        const auto& bundled = find_base(fixture.bundled, "Hyper PLA", mode.c_str(), base.c_str());
        CHECK(entry.at("sku") == bundled.at("sku"));
        CHECK(entry.at("library_id") == bundled.at("library_id"));
        CHECK_FALSE(entry.contains("filament_id"));
        CHECK(entry.at("spectrum") == original.at("spectrum"));
    }
    check_hex_fields(upgraded);
    check_translucent_metadata(upgraded);
}

TEST_CASE("invalid network spectra cannot replace a complete valid cache",
          "[DoubleWall][BaseColorSpectraCache]")
{
    ScopedSpectraCache fixture;
    REQUIRE(Cache::initialize());
    const auto response = material_response(fixture.bundled);
    REQUIRE(Cache::update_from_material_cache(response));
    auto cached = read_json(fixture.cache_file());
    REQUIRE(cached.at("entries").size() == 12);
    check_hex_fields(cached);
    check_translucent_metadata(cached);
    const std::string before = read_bytes(fixture.cache_file());

    SECTION("missing required source color") {
        auto invalid = response;
        invalid["data"].erase(invalid["data"].begin());
        CHECK_FALSE(Cache::update_from_material_cache(invalid));
    }
    SECTION("non-numeric measured spectrum") {
        auto invalid = response;
        std::string data = invalid["data"][0]["mixData"].get<std::string>();
        data.replace(data.find_last_of(',') + 1, std::string::npos, "invalid");
        invalid["data"][0]["mixData"] = data;
        CHECK_FALSE(Cache::update_from_material_cache(invalid));
    }
    SECTION("out-of-range measured spectrum") {
        auto invalid = response;
        std::string data = invalid["data"][0]["mixData"].get<std::string>();
        data.replace(data.find_last_of(',') + 1, std::string::npos, "100.01");
        invalid["data"][0]["mixData"] = data;
        CHECK_FALSE(Cache::update_from_material_cache(invalid));
    }
    SECTION("bundled Translucent resources missing during network refresh") {
        REQUIRE(boost::filesystem::remove(fixture.bundled_file()));
        CHECK_FALSE(Cache::update_from_material_cache(response));
    }
    CHECK(read_bytes(fixture.cache_file()) == before);
}

TEST_CASE("official palette uses bundled display colors without changing measured spectra",
          "[ColorDecomposeMetric][OfficialPalette]")
{
    ScopedSpectraCache fixture;
    REQUIRE(Cache::initialize());
    const std::array<std::array<const char*, 4>, 14> mappings{{
        {{"White", "3301010405", "#FFFFFF", "#E7E7DE"}},
        {{"Yellow", "3301010469", "#FCE300", "#EAD500"}},
        {{"Viva Magenta", "3301010461", "#BB2649", "#984363"}},
        {{"Blue", "3301010404", "#0385D3", "#007AC1"}},
        {{"Red", "3301010402", "#C12E1F", "#B8333C"}},
        {{"Black", "3301010406", "#000000", "#353536"}},
        {{"Green", "3301010468", "#4C8D2B", "#159E53"}},
        {{"Very Peri", "3301010463", "#6667AB", "#505891"}},
        {{"Orange", "3301010467", "#FF6A14", "#FF7B36"}},
        {{"Peach Fuzz", "3301010462", "#FFC197", "#F8BE89"}},
        {{"Cyan", "3301011399", "#0086D6", "#007DB0"}},
        {{"Magenta", "3301011400", "#EC008C", "#C54B85"}},
        {{"Yellow", "3301011398", "#FCE301", "#BDAF14"}},
        {{"White", "3301011397", "#FFFFFF", "#CACEC9"}}
    }};
    Json input = {{"source", "official/materialList"}, {"data", Json::array()},
                  {"untouched", Json::array({1, 2, 3})}};
    Json expected = input;
    for (size_t i = 0; i < mappings.size(); ++i) {
        const auto& mapping = mappings[i];
        const bool translucent = i >= 10;
        Json row = translucent ? translucent_palette_row(mapping[0]) : official_palette_row(mapping[0]);
        input["data"].push_back(row);
        row["colors"][0] = std::string(mapping[2]) + (translucent ? "" : "FF");
        row["sku"] = mapping[1];
        expected["data"].push_back(row);
        CAPTURE(mapping[0], mapping[1]);
        CHECK(expected_hex(find_sku(fixture.bundled,
            translucent ? "hyper_pla_translucent" : "hyper_pla", mapping[1])) == mapping[3]);
        CHECK(BaseColorSpectra::display_color_for_sku(mapping[1], "#112233") == mapping[2]);
    }
    const Json original = input;
    const std::string cache_before = read_bytes(fixture.cache_file());
    CHECK(Cache::resolve_official_colors(input) == expected);
    CHECK(input == original);
    CHECK(Cache::resolve_official_colors(expected) == expected);
    CHECK(read_bytes(fixture.cache_file()) == cache_before);
}

TEST_CASE("every bundled single-color SKU keeps its official display RGB",
          "[ColorDecomposeMetric][OfficialPalette][FilamentDisplayColor]")
{
    ScopedSpectraCache fixture;
    const std::string original = read_bytes(fixture.palette_file());
    const Json palette = read_json(fixture.palette_file());
    std::map<std::string, std::string> display_rgb_by_sku;
    for (const auto& row : palette.at("data")) {
        if (!row.contains("sku") || !row["sku"].is_string() || row["sku"].get<std::string>().empty() ||
            !row.contains("colors") || !row["colors"].is_array() || row["colors"].size() != 1)
            continue;
        const std::string sku = row["sku"].get<std::string>();
        const std::string swatch = row["colors"][0].get<std::string>();
        CAPTURE(sku, swatch);
        REQUIRE((swatch.size() == 7 || swatch.size() == 9));
        SRgb rgb{};
        REQUIRE(hex_to_rgb(swatch.substr(0, 7), rgb));
        const std::string display_rgb = rgb_to_hex(rgb);
        const auto inserted = display_rgb_by_sku.emplace(sku, display_rgb);
        REQUIRE((inserted.second || inserted.first->second == display_rgb));
        CHECK(BaseColorSpectra::display_color_for_sku(sku, "#112233") == display_rgb);
    }
    REQUIRE_FALSE(display_rgb_by_sku.empty());

    size_t measured_colors = 0;
    for (const char* collection : {"entries", "additional_materials"}) {
        if (!fixture.bundled.contains(collection)) continue;
        for (const auto& entry : fixture.bundled.at(collection)) {
            const std::string sku = entry.value("sku", "");
            const auto display = display_rgb_by_sku.find(sku);
            if (display == display_rgb_by_sku.end() || !entry.contains("spectrum")) continue;
            const std::string material = entry.at("material").get<std::string>();
            CAPTURE(sku, material);
            CHECK(BaseColorSpectra::display_color_hex(expected_hex(entry), material) == display->second);
            ++measured_colors;
        }
    }
    REQUIRE(measured_colors > 0);
    CHECK(read_bytes(fixture.palette_file()) == original);
}

TEST_CASE("discarded display table cannot override or extend the official palette",
          "[ColorDecomposeMetric][OfficialPalette][FilamentDisplayColor]")
{
    ScopedSpectraCache fixture;
    const Json palette = read_json(fixture.palette_file());
    for (const auto& row : palette.at("data"))
        REQUIRE(row.value("sku", "") != "excel-only");
    const Json discarded = {{"entries", Json::array({
        {{"sku", "3301011399"}, {"display_hex", "#ABCDEF"}},
        {{"sku", "excel-only"}, {"display_hex", "#654321"}}
    })}};
    write_json(fixture.resources / "filament_mixing" / "filament_display_colors.json", discarded);
    std::string expected_cyan = "#0086D6";
    SECTION("original palette is available") {}
    SECTION("missing original palette cannot fall back to the discarded table") {
        REQUIRE(boost::filesystem::remove(fixture.palette_file()));
        expected_cyan = "#112233";
    }
    BaseColorSpectra::invalidate();
    CHECK(BaseColorSpectra::display_color_for_sku("3301011399", "#112233") == expected_cyan);
    CHECK(BaseColorSpectra::display_color_for_sku("excel-only", "#112233") == "#112233");
}

TEST_CASE("official palette rejects conflicting material identities and finishes",
          "[ColorDecomposeMetric][OfficialPalette]")
{
    ScopedSpectraCache fixture;
    Json row = official_palette_row("Blue");
    SECTION("unrecognized material series") { row["id"] = "unknown"; }
    SECTION("unknown color cannot match by RGB") { row["colorEn"] = "not an official color"; }
    SECTION("another brand reuses the same material ID") { row["brand"] = "Polymaker"; }
    SECTION("missing material ID") { row.erase("id"); }
    SECTION("missing color name") { row.erase("colorEn"); }
    SECTION("another finish uses the same name") { row["mixSpecialAttr"] = "Silk"; }
    SECTION("opaque filament is not a translucent filament") { row["mixSpecialAttr"] = "Semi-transparent"; }
    SECTION("explicit SKU belongs to another filament") { row["sku"] = "3301011399"; }
    SECTION("unknown explicit SKU") { row["sku"] = "unknown"; }
    SECTION("empty explicit SKU") { row["sku"] = ""; }
    SECTION("non-string explicit SKU") { row["sku"] = 3301010404ULL; }
    SECTION("explicit library conflicts with the source") { row["library_id"] = "hyper_pla_translucent"; }
    SECTION("material name conflicts with the source series") { row["name"] = "Hyper PLA-Translucent"; }
    const Json input = {{"data", Json::array({row, official_palette_row("Blue")})}};
    Json expected = input;
    expected["data"][1]["colors"][0] = "#0385D3FF";
    expected["data"][1]["sku"] = "3301010404";
    CHECK(Cache::resolve_official_colors(input) == expected);
}

TEST_CASE("official palette updates known explicit identities and string swatches",
          "[ColorDecomposeMetric][OfficialPalette]")
{
    ScopedSpectraCache fixture;
    Json opaque = official_palette_row("Blue");
    opaque["brand"] = "Creality";
    opaque["library_id"] = "hyper_pla";
    opaque["sku"] = "3301010404";
    opaque["colors"] = "#112233";
    Json translucent = translucent_palette_row("Cyan");
    translucent["library_id"] = "hyper_pla_translucent";
    translucent["sku"] = "3301011399";
    Json input = {{"data", Json::array({opaque, translucent})}};
    Json expected = input;
    expected["data"][0]["colors"] = "#0385D3FF";
    expected["data"][1]["colors"][0] = "#0086D6";
    CHECK(Cache::resolve_official_colors(input) == expected);
}

TEST_CASE("official display colors remain independent of network spectra and available offline",
          "[ColorDecomposeMetric][OfficialPalette]")
{
    ScopedSpectraCache fixture;
    const Json input = {{"data", Json::array({official_palette_row("Blue"), translucent_palette_row("Cyan")})}};
    Json expected = input;
    expected["data"][0]["colors"][0] = "#0385D3FF";
    expected["data"][0]["sku"] = "3301010404";
    expected["data"][1]["colors"][0] = "#0086D6";
    expected["data"][1]["sku"] = "3301011399";
    SECTION("display colors are available before any network spectrum cache") {
        REQUIRE_FALSE(boost::filesystem::exists(fixture.cache_file()));
        CHECK(Cache::resolve_official_colors(input) == expected);
    }
    SECTION("network measurements can change without changing product display colors") {
        Json active = fixture.bundled;
        for (const double reflectance : {15.0, 45.0}) {
            CAPTURE(reflectance);
            replace_sku_spectrum(active, "3301010404", reflectance);
            replace_sku_spectrum(active, "3301011399", reflectance + 5.0);
            write_json(fixture.cache_file(), active);
            BaseColorSpectra::invalidate();
            CHECK(Cache::resolve_official_colors(input) == expected);
            CHECK(BaseColorSpectra::spectral_color_hex("#0385D3", "Hyper PLA") ==
                  expected_hex(find_sku(active, "hyper_pla", "3301010404")));
            CHECK(BaseColorSpectra::display_color_hex("#0385D3", "Hyper PLA") == "#0385D3");
            CHECK(BaseColorSpectra::display_color_for_sku("3301011399", "#000000") == "#0086D6");
        }
    }
    SECTION("missing spectrum resources do not remove product display colors") {
        REQUIRE(boost::filesystem::remove(fixture.bundled_file()));
        CHECK(Cache::resolve_official_colors(input) == expected);
    }
    SECTION("missing display resource preserves existing colors") {
        REQUIRE(boost::filesystem::remove(fixture.palette_file()));
        CHECK(Cache::resolve_official_colors(input) == input);
    }
    SECTION("conflicting product records freeze only the ambiguous swatch") {
        Json source = read_json(fixture.palette_file());
        const auto row = std::find_if(source["data"].begin(), source["data"].end(), [](const Json& value) {
            return value.value("id", "") == "01001" && value.value("colorEn", "") == "Blue";
        });
        REQUIRE(row != source["data"].end());
        Json conflict = *row;
        conflict["colors"][0] = "#010203FF";
        source["data"].push_back(conflict);
        write_json(fixture.palette_file(), source);
        expected["data"][0] = input["data"][0];
        CHECK(Cache::resolve_official_colors(input) == expected);
    }
}

TEST_CASE("shared display white resolves to the correct product spectrum",
          "[ColorDecomposeMetric][FilamentDisplayColor]")
{
    ScopedSpectraCache fixture;
    ReflectanceSpectrum actual{};
    CHECK_FALSE(BaseColorSpectra::lookup_spectrum_by_color("#FFFFFF", actual));
    CHECK_FALSE(BaseColorSpectra::lookup_spectrum_by_color("#FFFFFF", actual, "PLA"));
    CHECK(BaseColorSpectra::spectral_color_hex("#FFFFFF") == "#FFFFFF");
    REQUIRE(BaseColorSpectra::lookup_spectrum_by_color("#FFFFFF", actual, "Hyper PLA"));
    CHECK(actual == spectrum_of(find_sku(fixture.bundled, "hyper_pla", "3301010405")));
    REQUIRE(BaseColorSpectra::lookup_spectrum_by_color("#FFFFFF", actual, "Hyper PLA-Translucent @Creality K3"));
    CHECK(actual == spectrum_of(find_sku(fixture.bundled, "hyper_pla_translucent", "3301011397")));
    CHECK(BaseColorSpectra::spectral_color_hex("#FFFFFF", "Hyper PLA") == "#E7E7DE");
    CHECK(BaseColorSpectra::spectral_color_hex("#FFFFFF", "Creality Hyper PLA Translucent") == "#CACEC9");
    CHECK(BaseColorSpectra::display_color_hex("#E7E7DE", "Hyper PLA") == "#FFFFFF");
    CHECK(BaseColorSpectra::display_color_hex("#CACEC9", "Hyper PLA-Translucent") == "#FFFFFF");
    CHECK(BaseColorSpectra::display_color_for_sku("unknown", "#123456") == "#123456");
}

TEST_CASE("mixed color prediction and search share measured recipes before spectra",
          "[ColorDecomposeMetric][FilamentDisplayColor]")
{
    ScopedSpectraCache fixture;
    const std::vector<std::string> display_colors{"#0086D6", "#EC008C"};
    const std::vector<std::string> spectral_colors{"#007DB0", "#C54B85"};
    const std::vector<int> weights{15, 85};
    const std::vector<ReflectanceSpectrum> spectra{
        spectrum_of(find_sku(fixture.bundled, "hyper_pla_translucent", "3301011399")),
        spectrum_of(find_sku(fixture.bundled, "hyper_pla_translucent", "3301011400"))};
    const std::string spectral = km_blend_color_multi_with_spectra(spectral_colors, spectra, weights);
    REQUIRE(spectral != "#95518C");
    CHECK(BaseColorSpectra::predict_color_multi(display_colors, weights) == "#95518C");
    CHECK(BaseColorSpectra::predict_color_multi(spectral_colors, weights) == "#95518C");
    CHECK(BaseColorSpectra::predict_color_multi({"#EC008C", "#0086D6"}, {170, 30}) == "#95518C");
    CHECK(BaseColorSpectra::blend_color_multi_spectrum_first(display_colors, weights) == "#95518C");
    CHECK(BaseColorSpectra::blend_color_multi_spectrum_first(spectral_colors, weights) == "#95518C");
}

TEST_CASE("mixed color presentation falls back from unavailable measurements to spectra then polynomial",
          "[ColorDecomposeMetric][FilamentDisplayColor]")
{
    ScopedSpectraCache fixture;
    SECTION("missing measured recipes still use the available spectra") {
        REQUIRE(boost::filesystem::remove(fixture.resources / "filament_mixing" /
            "translucent_measured_recipes.json"));
        const std::vector<std::string> colors{"#0086D6", "#EC008C"};
        const std::vector<int> weights{15, 85};
        const std::vector<ReflectanceSpectrum> spectra{
            spectrum_of(find_sku(fixture.bundled, "hyper_pla_translucent", "3301011399")),
            spectrum_of(find_sku(fixture.bundled, "hyper_pla_translucent", "3301011400"))};
        const std::string expected = km_blend_color_multi_with_spectra(colors, spectra, weights);
        CHECK(BaseColorSpectra::predict_color_multi(colors, weights) == expected);
    }
    SECTION("four-component recipes outside the measured dataset use spectra") {
        const std::vector<std::string> colors{"#0086D6", "#EC008C", "#FCE301", "#FFFFFF"};
        const std::vector<int> weights{25, 25, 25, 25};
        const std::vector<ReflectanceSpectrum> spectra{
            spectrum_of(find_sku(fixture.bundled, "hyper_pla_translucent", "3301011399")),
            spectrum_of(find_sku(fixture.bundled, "hyper_pla_translucent", "3301011400")),
            spectrum_of(find_sku(fixture.bundled, "hyper_pla_translucent", "3301011398")),
            spectrum_of(find_sku(fixture.bundled, "hyper_pla_translucent", "3301011397"))};
        const std::string expected = km_blend_color_multi_with_spectra(colors, spectra, weights);
        CHECK(BaseColorSpectra::predict_color_multi(colors, weights) == expected);
        CHECK(BaseColorSpectra::predict_color_multi(colors, weights, "Hyper PLA-Translucent") == expected);
    }
    SECTION("an unmeasured component uses the existing polynomial mixer") {
        const std::vector<std::string> colors{"#123456", "#ABCDEF"};
        const std::vector<int> weights{35, 65};
        const std::string expected = blend_color_multi(colors, weights);
        CHECK(BaseColorSpectra::predict_color_multi(colors, weights) == expected);
    }
}

TEST_CASE("pure prediction uses product colors and ignores zero-weight components",
          "[ColorDecomposeMetric][FilamentDisplayColor]")
{
    ScopedSpectraCache fixture;
    CHECK(BaseColorSpectra::predict_color_multi({"#007DB0"}, {100}) == "#0086D6");
    CHECK(BaseColorSpectra::predict_color_multi({"#007DB0", "#C54B85", "invalid"}, {100, 0, 0}) == "#0086D6");
    CHECK(BaseColorSpectra::predict_color_multi({"#007DB0", "#007DB0"}, {30, 70}) == "#0086D6");
    // Legacy spectral RGB and the new product swatch identify the same pigment.
    CHECK(BaseColorSpectra::predict_color_multi({"#007DB0", "#0086D6"}, {30, 70}) == "#0086D6");
    CHECK(BaseColorSpectra::blend_color_multi_spectrum_first({"#007DB0", "#0086D6"}, {30, 70}) == "#007DB0");
    CHECK(BaseColorSpectra::predict_color_multi({"#CACEC9", "#007DB0"}, {100, 0}) == "#FFFFFF");
    CHECK(BaseColorSpectra::predict_color_multi({"#123456", "#ABCDEF"}, {100, 0}) == "#123456");
    CHECK(BaseColorSpectra::blend_color_multi_spectrum_first({"#0086D6", "invalid"}, {100, 0}) == "#007DB0");
    CHECK(BaseColorSpectra::blend_color_multi_spectrum_first({"#FFFFFF"}, {100}, "Hyper PLA-Translucent") == "#CACEC9");
}

TEST_CASE("official palette refreshes matching transparency and stale color arrays",
          "[ColorDecomposeMetric][OfficialPalette]")
{
    ScopedSpectraCache fixture;
    const Json catalog = read_json(fixture.palette_file());
    const auto product = [&](const char* material, const char* color) {
        const auto found = std::find_if(catalog.at("data").begin(), catalog.at("data").end(), [&](const Json& row) {
            return row.value("name", "") == material && row.value("colorEn", "") == color;
        });
        REQUIRE(found != catalog.at("data").end());
        return *found;
    };
    SECTION("semi-transparent PETG keeps its official alpha while RGB updates") {
        Json expected_row = product("CR-PETG", "Transparent Wine Red");
        REQUIRE(expected_row.at("colors")[0] == "#87234180");
        Json old_row = expected_row;
        old_row["colors"][0] = "#D05A5780";
        CHECK(Cache::resolve_official_colors(Json{{"data", Json::array({old_row})}}) ==
              Json{{"data", Json::array({expected_row})}});
    }
    SECTION("semi-transparent ABS keeps its official alpha while RGB updates") {
        Json expected_row = product("Hyper ABS", "Translucent Yellow");
        REQUIRE(expected_row.at("colors")[0] == "#F4DA4080");
        Json old_row = expected_row;
        old_row["colors"][0] = "#EED54080";
        CHECK(Cache::resolve_official_colors(Json{{"data", Json::array({old_row})}}) ==
              Json{{"data", Json::array({expected_row})}});
    }
    SECTION("a user's different alpha remains untouched") {
        Json row = product("CR-PETG", "Transparent Wine Red");
        row["colors"][0] = "#D05A5740";
        const Json input = {{"data", Json::array({row})}};
        CHECK(Cache::resolve_official_colors(input) == input);
    }
    SECTION("an opaque product does not overwrite a transparent customization") {
        Json row = product("Hyper PLA", "Blue");
        row["colors"][0] = "#11223380";
        const Json input = {{"data", Json::array({row})}};
        CHECK(Cache::resolve_official_colors(input) == input);
    }
    SECTION("the official white swatch removes an obsolete extra color") {
        Json expected_row = product("CR-Silk", "White");
        REQUIRE(expected_row.at("colors") == Json::array({"#FFFFFFFF"}));
        Json old_row = expected_row;
        old_row["colors"].push_back("#BB5A29FF");
        CHECK(Cache::resolve_official_colors(Json{{"data", Json::array({old_row})}}) ==
              Json{{"data", Json::array({expected_row})}});
    }
    SECTION("the official rainbow swatch can update its color count") {
        Json expected_row = product("CR-PLA", "Rainbow");
        REQUIRE(expected_row.at("colors") == Json::array({"#2AB192FF", "#FFC945FF", "#FC9452FF", "#AE5588FF", "#555685FF"}));
        Json old_row = expected_row;
        old_row["colors"] = Json::array({"#555685FF", "#2AB192FF", "#C6E86CFF", "#FFC945FF", "#FF9EA3FF", "#AE5588FF"});
        CHECK(Cache::resolve_official_colors(Json{{"data", Json::array({old_row})}}) ==
              Json{{"data", Json::array({expected_row})}});
    }
}
