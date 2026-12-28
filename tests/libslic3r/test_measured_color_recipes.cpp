#include <catch2/catch.hpp>

#include "libslic3r/ColorDecomposeKM.hpp"
#include "cr_km_recipe.h"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr const char* measured_filename = "translucent_measured_recipes.json";

struct ScopedMeasuredRecipes {
    const std::string previous = Slic3r::resources_dir();
    const boost::filesystem::path bundled =
        boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    boost::filesystem::path temporary;

    ScopedMeasuredRecipes() { Slic3r::set_resources_dir(bundled.string()); }
    ~ScopedMeasuredRecipes()
    {
        Slic3r::set_resources_dir(previous);
        if (!temporary.empty()) {
            boost::system::error_code error;
            boost::filesystem::remove_all(temporary, error);
        }
    }

    void use_temporary(const std::string* contents = nullptr)
    {
        temporary = boost::filesystem::temp_directory_path() /
            boost::filesystem::unique_path("measured-recipes-%%%%-%%%%-%%%%");
        boost::filesystem::create_directories(temporary / "filament_mixing");
        boost::filesystem::copy_file(bundled / "filament_mixing" / "base_color_spectra.json",
                                     temporary / "filament_mixing" / "base_color_spectra.json");
        const auto palette = boost::filesystem::path("profiles") / "Creality" / "filament" / "filaments_color.json";
        boost::filesystem::create_directories((temporary / palette).parent_path());
        boost::filesystem::copy_file(bundled / palette, temporary / palette);
        if (contents) {
            boost::nowide::ofstream output((temporary / "filament_mixing" / measured_filename).string());
            REQUIRE(output.good());
            output << *contents;
            output.close();
        }
        Slic3r::set_resources_dir(temporary.string());
    }

    nlohmann::json catalog() const
    {
        boost::nowide::ifstream input((bundled / "filament_mixing" / measured_filename).string());
        REQUIRE(input.good());
        return nlohmann::json::parse(input);
    }
};

const std::map<std::string, std::string> spectral_keys{
    {"Cyan", "#007DB0"}, {"Magenta", "#C54B85"},
    {"Yellow", "#BDAF14"}, {"White", "#CACEC9"}
};

// Check the resource-aware library directly so these tests also verify the
// measured-to-spectral fallback boundary, without a second slicer algorithm.
std::string measured_mix(const std::vector<std::string>& colors, const std::vector<int>& weights)
{
    if (colors.size() != weights.size()) return {};
    Slic3r::BaseColorSpectra::initialize();
    std::vector<const char*> pointers;
    for (const auto& color : colors) pointers.push_back(color.c_str());
    CRColorPrediction result{};
    if (cr_close_predict_color_hexes(pointers.data(), weights.data(), static_cast<unsigned int>(colors.size()),
            "Hyper PLA-Translucent", 0, &result) != CR_MATCH_OK || result.mix_model != CR_MATCH_MODEL_MEASURED)
        return {};
    return Slic3r::rgb_to_hex({result.rgb.r, result.rgb.g, result.rgb.b});
}

} // namespace

TEST_CASE("all translucent measurements resolve by pigment identity and normalized recipe",
          "[MeasuredColorRecipes]")
{
    ScopedMeasuredRecipes resources;
    const auto catalog = resources.catalog();
    REQUIRE(catalog.at("entries").size() == 138);
    for (const auto& entry : catalog.at("entries")) {
        INFO(entry.at("sample_id").get<std::string>());
        std::vector<std::string> colors;
        for (const auto& component : entry.at("components"))
            colors.push_back(spectral_keys.at(component.at("key").get<std::string>()));
        std::vector<int> weights = entry.at("ratios").get<std::vector<int>>();
        const std::string expected = entry.at("measured_rgb").get<std::string>();
        CHECK(measured_mix(colors, weights) == expected);
        std::reverse(colors.begin(), colors.end());
        std::reverse(weights.begin(), weights.end());
        for (int& weight : weights)
            weight *= 100;
        CHECK(measured_mix(colors, weights) == expected);
    }
}

TEST_CASE("translucent off-grid predictions match the reference Lab interpolation",
          "[MeasuredColorRecipes]")
{
    ScopedMeasuredRecipes resources;
    CHECK(measured_mix({"#007DB0", "#C54B85"}, {17, 83}) == "#92528D");
    // Continue the measured end segment outside the measured 15%-85% interval.
    CHECK(measured_mix({"#007DB0", "#C54B85"}, {14, 86}) == "#96508C");
    // Independently calculated from the nearest CM W anchors 50/20/30,
    // 55/15/30 and 65/15/20 with squared distances 58, 68 and 128.
    CHECK(measured_mix({"#007DB0", "#C54B85", "#CACEC9"}, {57, 23, 20}) == "#6177B1");
    CHECK(measured_mix({"#CACEC9", "#007DB0", "#C54B85"}, {20, 57, 23}) == "#6177B1");
}

TEST_CASE("translucent recipes ignore inactive pigments and merge repeated pigments",
          "[MeasuredColorRecipes]")
{
    ScopedMeasuredRecipes resources;
    CHECK(measured_mix({"#007db0", "#C54B85", "invalid"}, {15, 85, 0}) == "#95518C");
    CHECK(measured_mix({"#007DB0", "#C54B85", "#007DB0"}, {5, 85, 10}) == "#95518C");
    // Arbitrary integer weights round to whole percentages as in the reference.
    CHECK(measured_mix({"#007DB0", "#C54B85"}, {1699, 8301}) == "#92528D");
    CHECK(measured_mix({"#007DB0", "#007DB0"}, {50, 50}).empty());
    CHECK(measured_mix({"#007DB0", "#C54B85"}, {100, 0}).empty());
    CHECK(measured_mix({"#007DB0"}, {100}).empty());
}

TEST_CASE("unsupported translucent inputs preserve the caller fallback",
          "[MeasuredColorRecipes]")
{
    ScopedMeasuredRecipes resources;
    CHECK(measured_mix({}, {}).empty());
    CHECK(measured_mix({"#007DB0", "#C54B85"}, {1}).empty());
    CHECK(measured_mix({"#007DB0", "#C54B85"}, {-1, 101}).empty());
    CHECK(measured_mix({"#007DB0", "#C54B85"}, {0, 0}).empty());
    CHECK(measured_mix({"#007AC1", "#984363"}, {50, 50}).empty());
    // Dataset RGBs identify the reference program's palette, not this product.
    CHECK(measured_mix({"#0090DA", "#E24585"}, {15, 85}).empty());
    CHECK(measured_mix({"#007DB0", "#123456"}, {50, 50}).empty());
    CHECK(measured_mix({"#007DB0", "#C54B85", "#BDAF14", "#CACEC9"}, {25, 25, 25, 25}).empty());
}

TEST_CASE("missing or malformed measured recipe resources preserve the caller fallback",
          "[MeasuredColorRecipes]")
{
    ScopedMeasuredRecipes resources;
    SECTION("missing resource") {
        resources.use_temporary();
    }
    SECTION("invalid JSON") {
        const std::string contents = "{invalid";
        resources.use_temporary(&contents);
    }
    SECTION("invalid entries") {
        const std::string contents = R"({"entries":[null,{"mode":"CMYW","material":"Creality Hyper PLA Translucent","source":"measured","components":[{},{}],"ratios":[15,85],"measured_rgb":"#95518C"}]})";
        resources.use_temporary(&contents);
    }
    CHECK(measured_mix({"#007DB0", "#C54B85"}, {15, 85}).empty());
}

TEST_CASE("measured recipe files use component names and skip malformed records",
          "[MeasuredColorRecipes]")
{
    ScopedMeasuredRecipes resources;
    auto catalog = resources.catalog();
    nlohmann::json valid = catalog.at("entries").front();
    for (auto& component : valid["components"])
        component["rgb"] = "unused reference key";
    auto invalid = valid;
    invalid["ratios"][0] = "bad ratio";
    auto wrong_material = valid;
    wrong_material["material"] = "Another PLA";
    const std::string contents = nlohmann::json{{"entries", {invalid, wrong_material, valid}}}.dump();
    resources.use_temporary(&contents);
    CHECK(measured_mix({"#007DB0", "#C54B85"}, {15, 85}) == "#95518C");
    // A lone measured point is useful only for its exact recipe.
    CHECK(measured_mix({"#007DB0", "#C54B85"}, {17, 83}).empty());
}
