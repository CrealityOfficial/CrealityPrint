#include <catch2/catch.hpp>

#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/VirtualFilamentResolver.hpp"
#include "libslic3r/DoubleWallValidation.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ColorDecomposeKM.hpp"
#include "libslic3r/ColorDecomposeRecipe.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/WipeTowerPreview.hpp"
#include "slic3r/GUI/FilamentSelection.hpp"
#include "slic3r/GUI/DoubleWallColorChange.hpp"
#include "slic3r/GUI/DoubleWallSurfaceWarning.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <memory>
#include <numeric>
#include <set>
#include <tuple>

using namespace Slic3r;

TEST_CASE("double wall color changes recognize only wall order and widths", "[MixedFilament][DoubleWallColorChange]")
{
    CHECK(GUI::is_double_wall_color_parameter("wall_sequence"));
    CHECK(GUI::is_double_wall_color_parameter("outer_wall_line_width"));
    CHECK(GUI::is_double_wall_color_parameter("inner_wall_line_width"));
    CHECK_FALSE(GUI::is_double_wall_color_parameter(""));
    CHECK_FALSE(GUI::is_double_wall_color_parameter("wall_loops"));
    CHECK_FALSE(GUI::is_double_wall_color_parameter("outer_wall_line_width#0"));
}

TEST_CASE("double wall color warnings require a public recipe in the filament list", "[MixedFilament][DoubleWallColorChange]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    MixedFilamentManager manager;
    manager.add_custom_filament(2, 3, 50, colors); // Hidden helper, F4.
    manager.add_custom_filament(1, 1, 0, colors);  // Public owner after the helper, F5.
    manager.add_custom_filament(1, 2, 50, colors); // Ordinary mixed filament, F6.
    auto& rows = manager.mixed_filaments();
    rows[0].internal = true;
    rows[1].inner_wall_filaments = {4};
    const auto present = [&] {
        return GUI::has_double_wall_filament(colors.size(), manager);
    };

    SECTION("a defined public recipe qualifies before any model assignment") {
        const std::string definitions = manager.serialize_custom_entries();
        CHECK(present());
        CHECK(manager.serialize_custom_entries() == definitions);
    }
    SECTION("ordinary mixed filaments alone do not qualify") {
        MixedFilamentManager ordinary;
        ordinary.add_custom_filament(1, 2, 50, colors);
        CHECK_FALSE(GUI::has_double_wall_filament(colors.size(), ordinary));
    }
    SECTION("a hidden helper alone does not qualify even with an inner override") {
        MixedFilamentManager helpers;
        helpers.add_custom_filament(2, 3, 50, colors);
        helpers.mixed_filaments().front().internal = true;
        helpers.mixed_filaments().front().inner_wall_filaments = {2};
        CHECK_FALSE(GUI::has_double_wall_filament(colors.size(), helpers));
    }
    SECTION("a physical inner wall also qualifies") {
        rows[1].inner_wall_filaments = {3};
        CHECK(present());
    }
    SECTION("an ordinary recipe with no inner override does not qualify") {
        rows[1].inner_wall_filaments.clear();
        CHECK_FALSE(present());
    }
    SECTION("default and out of range inner references do not qualify") {
        rows[1].inner_wall_filaments = {0, 7};
        CHECK_FALSE(present());
        rows[1].inner_wall_filaments.push_back(4);
        CHECK(present());
    }
    SECTION("an allocated recipe with a missing source does not qualify") {
        rows[1].component_a = 0;
        REQUIRE(rows[1].occupies_virtual_slot());
        REQUIRE_FALSE(rows[1].is_available(colors.size()));
        CHECK_FALSE(present());
    }
    SECTION("a disabled incomplete recipe retains its ID without qualifying") {
        rows[1].component_a = 0;
        rows[1].enabled = false;
        REQUIRE(rows[1].occupies_virtual_slot());
        CHECK_FALSE(present());
    }
    SECTION("an internal owner does not qualify as a public double wall recipe") {
        rows[1].internal = true;
        CHECK_FALSE(present());
    }
    SECTION("serialized public recipes qualify without model assignments") {
        MixedFilamentManager loaded;
        const std::string definitions = manager.serialize_custom_entries();
        loaded.load_custom_entries(definitions, colors);
        CHECK(GUI::has_double_wall_filament(colors.size(), loaded));
        CHECK(loaded.resolve_inner_wall_filament(5, colors.size(), 0) == 4);
        CHECK(loaded.serialize_custom_entries() == definitions);
    }

    MixedFilamentManager empty;
    CHECK_FALSE(GUI::has_double_wall_filament(0, empty));
    CHECK_FALSE(GUI::has_double_wall_filament(colors.size(), empty));
}

TEST_CASE("double wall process validation requires a usable public recipe", "[MixedFilament][DoubleWallValidation][DoubleWallWallGeneratorValidation]")
{
    const int wall_loops = GENERATE(0, 1, 2, 4);
    const std::vector<std::string> colors = {"#ff0000", "#00ff00"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors); // Public owner F3, no model assignment needed.
    manager.add_custom_filament(1, 2, 50, colors); // Hidden helper F4.
    auto& rows = manager.mixed_filaments();
    rows[0].inner_wall_filaments = {4};
    rows[1].internal = true;
    bool qualifies = true;

    SECTION("an unused public recipe qualifies") {}
    SECTION("a physical inner wall qualifies") { rows[0].inner_wall_filaments = {2}; }
    SECTION("default and invalid inner references do not qualify") {
        rows[0].inner_wall_filaments = {0, 5};
        qualifies = false;
    }
    SECTION("ordinary recipes do not qualify") {
        rows[0].inner_wall_filaments.clear();
        qualifies = false;
    }
    SECTION("hidden recipes alone do not qualify") {
        rows[0].internal = true;
        qualifies = false;
    }
    SECTION("disabled recipes do not qualify") {
        rows[0].enabled = false;
        qualifies = false;
    }
    SECTION("incomplete recipes do not qualify") {
        rows[0].component_a = 0;
        qualifies = false;
    }
    SECTION("deleted recipes do not qualify") {
        rows[0].deleted = true;
        qualifies = false;
    }
    SECTION("an empty list does not qualify") {
        rows.clear();
        qualifies = false;
    }

    CAPTURE(wall_loops, qualifies);
    CHECK(has_public_double_wall_filament(colors.size(), manager) == qualifies);
    CHECK(GUI::has_double_wall_filament(colors.size(), manager) == qualifies);
    CHECK(requires_double_wall_wall_loops(wall_loops, colors.size(), manager) == (qualifies && wall_loops < 2));
    CHECK_FALSE(requires_double_wall_classic_generator(PerimeterGeneratorType::Classic, colors.size(), manager));
    CHECK(requires_double_wall_classic_generator(PerimeterGeneratorType::Arachne, colors.size(), manager) == qualifies);
}

TEST_CASE("filament selectors hide inner helpers without renumbering public slots", "[MixedFilament][FilamentSelection]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);  // Public two-wall owner, F4.
    manager.add_custom_filament(2, 3, 50, colors); // Hidden inner helper, F5.
    manager.add_custom_filament(3, 3, 0, colors);  // Public row after the helper, F6.
    manager.add_custom_filament(1, 2, 50, colors); // Incomplete public row, F7.
    manager.add_custom_filament(2, 2, 0, colors);  // Deleted row has no slot.
    manager.add_custom_filament(1, 3, 50, colors); // Disabled complete row has no slot.
    auto& rows = manager.mixed_filaments();
    rows[0].inner_wall_filaments = {5};
    rows[1].internal = true;
    rows[1].inner_wall_owner_stable_id = rows[0].stable_id;
    rows[3].component_a = 0;
    rows[3].enabled = false;
    rows[4].deleted = true;
    rows[4].enabled = false;
    rows[5].enabled = false;

    const auto check_selection = [&](const MixedFilamentManager& mixed) {
        const std::vector<unsigned int> expected = {1, 2, 3, 4, 6, 7};
        CHECK(GUI::user_visible_filament_ids(colors.size(), mixed) == expected);
        for (unsigned int id : expected)
            CHECK(GUI::is_user_visible_filament(id, colors.size(), mixed));
        CHECK_FALSE(GUI::is_user_visible_filament(0, colors.size(), mixed));
        CHECK_FALSE(GUI::is_user_visible_filament(5, colors.size(), mixed));
        CHECK_FALSE(GUI::is_user_visible_filament(8, colors.size(), mixed));
        CHECK(mixed.total_filaments(colors.size()) == 7);
        CHECK(mixed.display_colors().size() == 4);

        const MixedFilament* helper = mixed.mixed_filament_from_id(5, colors.size());
        REQUIRE(helper != nullptr);
        CHECK(helper->internal);
        CHECK(helper->is_available(colors.size()));
        const MixedFilament* incomplete = mixed.mixed_filament_from_id(7, colors.size());
        REQUIRE(incomplete != nullptr);
        CHECK_FALSE(incomplete->is_available(colors.size()));

        // Filtering UI choices must not remove helpers from wall or usage resolution.
        CHECK(mixed.resolve_inner_wall_filament(4, colors.size(), 0) == 5);
        CHECK(mixed.resolve_infill_filament(4, colors.size()) == 5);
        const unsigned int inner_component = mixed.resolve(5, colors.size(), 0);
        CHECK((inner_component == 2 || inner_component == 3));
        const ExpandedFilamentUsage usage = mixed.expand_filament_usage({4}, colors.size());
        REQUIRE(usage.valid());
        CHECK(usage.physical_filament_ids == std::vector<unsigned int>{1, 2, 3});
    };
    check_selection(manager);

    MixedFilamentManager loaded;
    loaded.load_custom_entries(manager.serialize_custom_entries(), colors);
    check_selection(loaded);

    MixedFilamentManager empty;
    CHECK(GUI::user_visible_filament_ids(0, empty).empty());
    CHECK_FALSE(GUI::is_user_visible_filament(1, 0, empty));
}

TEST_CASE("mixed filament inner wall override round trips", "[MixedFilament]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 2, 50, colors);

    const unsigned int virtual_id = unsigned(colors.size() + 1);
    REQUIRE(manager.resolve_inner_wall_filament(virtual_id, colors.size(), 0) == virtual_id);

    manager.mixed_filaments().back().inner_wall_filaments = {2, 1, 0};
    REQUIRE(manager.resolve_inner_wall_filament(virtual_id, colors.size(), 0) == 2);
    REQUIRE(manager.resolve_inner_wall_filament(virtual_id, colors.size(), 1) == 1);
    REQUIRE(manager.resolve_inner_wall_filament(virtual_id, colors.size(), 2) == virtual_id);
    REQUIRE(manager.resolve_inner_wall_filament(virtual_id, colors.size(), 3) == virtual_id);

    const std::string serialized = manager.serialize_custom_entries();
    REQUIRE(serialized.find(",h2/1/0") != std::string::npos);

    MixedFilamentManager loaded;
    loaded.load_custom_entries(serialized, colors);
    REQUIRE(loaded.mixed_filaments().size() == 1);
    REQUIRE(loaded.mixed_filaments().front().inner_wall_filaments == std::vector<unsigned int>{2, 1, 0});
    REQUIRE(loaded.resolve_inner_wall_filament(virtual_id, colors.size(), 1) == 1);

    loaded.mixed_filaments().front().inner_wall_filaments = {3, 1, 0};
    const std::string changed = loaded.serialize_custom_entries();
    REQUIRE_FALSE(MixedFilamentManager::is_definitions_change_append_only(serialized, changed));
}

TEST_CASE("a single double wall inner recipe applies to every inner wall", "[MixedFilament][InnerWall]")
{
    const std::vector<std::string> colors = {"#ffffff", "#00ffff", "#ff0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors); // F4: pure outer wall.
    manager.add_custom_filament(2, 3, 50, colors); // F5: inner mixture.
    manager.mixed_filaments().back().internal = true;
    const unsigned int outer_id = 4;
    unsigned int inner_id = 5;
    unsigned int expected = inner_id;
    SECTION("a mixed inner recipe is used by every inner wall") {}
    SECTION("a physical inner material is used by every inner wall") {
        inner_id = expected = 2;
    }
    SECTION("an explicit default keeps the owning recipe") {
        inner_id = 0;
        expected = outer_id;
    }
    manager.mixed_filaments().front().inner_wall_filaments = {inner_id};

    MixedFilamentManager loaded;
    loaded.load_custom_entries(manager.serialize_custom_entries(), colors);
    REQUIRE(loaded.mixed_filaments().size() == 2);
    for (const MixedFilamentManager* current : {&manager, &loaded}) {
        CHECK(current->resolve(outer_id, colors.size(), 0) == 1);
        CHECK(current->resolve(outer_id, colors.size(), 1) == 1);
        for (size_t inner_index : {0u, 1u, 2u, 3u, 7u, 63u}) {
            CAPTURE(inner_id, inner_index);
            CHECK(current->resolve_inner_wall_filament(outer_id, colors.size(), inner_index) == expected);
        }
    }
}

TEST_CASE("mixed filament usage includes inner wall overrides", "[MixedFilament]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    MixedFilamentManager manager;
    std::vector<unsigned int> expected;

    SECTION("two component body") {
        manager.add_custom_filament(1, 2, 50, colors);
        expected = {1, 2, 3};
    }
    SECTION("single component body") {
        manager.add_custom_filament(1, 1, 0, colors);
        expected = {1, 3};
    }

    // Repeated and default overrides must not inflate the physical count.
    manager.mixed_filaments().back().inner_wall_filaments = {3, 0, 3};
    const unsigned int virtual_id = unsigned(colors.size() + 1);
    const ExpandedFilamentUsage usage = manager.expand_filament_usage({virtual_id, 1}, colors.size());
    REQUIRE(usage.valid());
    REQUIRE(usage.has_mixed_filament);
    REQUIRE(usage.physical_filament_ids == expected);
}

TEST_CASE("mixed filament inner walls default to the mixed recipe", "[MixedFilament]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00"};
    MixedFilamentManager manager;
    manager.load_custom_entries("1,2,1,1,50", colors);

    REQUIRE(manager.mixed_filaments().size() == 1);
    REQUIRE(manager.mixed_filaments().front().inner_wall_filaments.empty());
    REQUIRE(manager.resolve_inner_wall_filament(3, colors.size(), 0) == 3);
}

TEST_CASE("mixed filament inner wall override follows physical filament deletion", "[MixedFilament]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 3, 50, colors);
    manager.mixed_filaments().back().inner_wall_filaments = {3, 2, 0};

    manager.remove_physical_filament(2, colors.size());
    REQUIRE(manager.mixed_filaments().back().inner_wall_filaments ==
            std::vector<unsigned int>{2, MixedFilament::MissingInnerWallFilament, 0});

    manager.remove_physical_filament(2, colors.size() - 1);
    REQUIRE(manager.mixed_filaments().back().inner_wall_filaments ==
            std::vector<unsigned int>{MixedFilament::MissingInnerWallFilament, MixedFilament::MissingInnerWallFilament, 0});
}

TEST_CASE("single component virtual filament preserves inner wall overrides", "[MixedFilament]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);

    REQUIRE(manager.mixed_filaments().size() == 1);
    MixedFilament &single = manager.mixed_filaments().front();
    REQUIRE(single.is_single_component());
    REQUIRE(single.is_available(colors.size()));
    REQUIRE(manager.enabled_count() == 1);

    const unsigned int virtual_id = unsigned(colors.size() + 1);
    single.inner_wall_filaments = {2, 0};
    REQUIRE(manager.resolve(virtual_id, colors.size(), 0) == 1);
    REQUIRE(manager.resolve(virtual_id, colors.size(), 1) == 1);
    REQUIRE(manager.resolve_inner_wall_filament(virtual_id, colors.size(), 0) == 2);
    REQUIRE(manager.resolve_inner_wall_filament(virtual_id, colors.size(), 1) == virtual_id);

    const std::string serialized = manager.serialize_custom_entries();
    MixedFilamentManager loaded;
    loaded.load_custom_entries(serialized, colors);
    REQUIRE(loaded.mixed_filaments().size() == 1);
    REQUIRE(loaded.mixed_filaments().front().is_single_component());
    REQUIRE(loaded.mixed_filaments().front().inner_wall_filaments == std::vector<unsigned int>{2, 0});

    loaded.auto_generate(colors);
    const auto custom = std::find_if(loaded.mixed_filaments().begin(), loaded.mixed_filaments().end(),
        [](const MixedFilament &mixed) { return mixed.is_single_component(); });
    REQUIRE(custom != loaded.mixed_filaments().end());
    REQUIRE(custom->is_available(colors.size()));
}

TEST_CASE("mixed filament infill follows the innermost inner wall override", "[MixedFilament]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 2, 50, colors);
    const unsigned int virtual_id = unsigned(colors.size() + 1);

    SECTION("no override keeps the mixed recipe") {
        REQUIRE(manager.resolve_infill_filament(virtual_id, colors.size()) == virtual_id);
        REQUIRE(manager.resolve_infill_filament(1, colors.size()) == 1);
    }
    SECTION("innermost override wins") {
        manager.mixed_filaments().back().inner_wall_filaments = {1, 0, 3};
        REQUIRE(manager.resolve_infill_filament(virtual_id, colors.size()) == 3);
    }
    SECTION("outer override is used when the inner walls follow the recipe") {
        manager.mixed_filaments().back().inner_wall_filaments = {2, 0, 0};
        REQUIRE(manager.resolve_infill_filament(virtual_id, colors.size()) == 2);
    }
    SECTION("override may reference another mixed filament") {
        manager.add_custom_filament(1, 3, 50, colors);
        const unsigned int other_virtual_id = virtual_id + 1;
        manager.mixed_filaments().front().inner_wall_filaments = {other_virtual_id, 0};
        REQUIRE(manager.resolve_infill_filament(virtual_id, colors.size()) == other_virtual_id);
    }
}

TEST_CASE("double wall usage includes every inner mixture component", "[MixedFilament]")
{
    const std::vector<std::string> colors(12, "#808080");
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);
    manager.add_custom_filament(2, 3, 50, colors);
    const unsigned int outer_id = unsigned(colors.size() + 1);
    const unsigned int inner_id = outer_id + 1;
    manager.mixed_filaments().front().inner_wall_filaments = {inner_id};
    MixedFilament &inner = manager.mixed_filaments().back();
    inner.distribution_mode = int(MixedFilament::LayerCycle);
    inner.gradient_component_ids = "2|3|11|12";

    std::vector<unsigned int> expected;
    SECTION("four component mixture includes multi-digit filament IDs") {
        inner.gradient_component_weights = "25/25/25/25";
        expected = {1, 2, 3, 11, 12};
    }
    SECTION("unused components do not require a nozzle mapping") {
        inner.gradient_component_weights = "25/25/50/0";
        expected = {1, 2, 3, 11};
    }

    const ExpandedFilamentUsage usage = manager.expand_filament_usage({outer_id}, colors.size());
    REQUIRE(usage.valid());
    REQUIRE(usage.has_mixed_filament);
    REQUIRE(usage.physical_filament_ids == expected);
}

TEST_CASE("Wipe tower preview counts hidden inner mixtures before slicing", "[MixedFilament][WipeTowerPreview]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);
    manager.add_custom_filament(2, 3, 50, colors);
    const int outer_id = int(colors.size() + 1);
    const unsigned int inner_id = unsigned(outer_id + 1);
    manager.mixed_filaments().front().inner_wall_filaments = {inner_id};
    manager.mixed_filaments().back().internal = true;
    manager.mixed_filaments().back().inner_wall_owner_stable_id = manager.mixed_filaments().front().stable_id;

    SECTION("painting a pure outer wall also requires the inner mixture's tower") {
        CHECK(GUI::wipe_tower_preview_filament_count({1, outer_id}, colors.size(), manager) == 3);
    }
    SECTION("assigning the recipe to the whole model counts the same physical filaments") {
        CHECK(GUI::wipe_tower_preview_filament_count({outer_id}, colors.size(), manager) == 3);
    }
    SECTION("reopening a project retains the hidden inner mixture") {
        MixedFilamentManager loaded;
        loaded.load_custom_entries(manager.serialize_custom_entries(), colors);
        CHECK(GUI::wipe_tower_preview_filament_count({outer_id}, colors.size(), loaded) == 3);
    }
    SECTION("removing the inner mixture returns to a single physical filament") {
        manager.mixed_filaments().front().inner_wall_filaments.clear();
        CHECK(GUI::wipe_tower_preview_filament_count({1, outer_id}, colors.size(), manager) == 1);
    }
    SECTION("an inner wall using the outer color does not require another filament") {
        manager.mixed_filaments().front().inner_wall_filaments = {1};
        CHECK(GUI::wipe_tower_preview_filament_count({1, outer_id}, colors.size(), manager) == 1);
    }
}

TEST_CASE("Wipe tower preview counts multi-digit components and ignores zero weights", "[MixedFilament][WipeTowerPreview]")
{
    const std::vector<std::string> colors(12, "#808080");
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);
    manager.add_custom_filament(2, 3, 50, colors);
    const int outer_id = int(colors.size() + 1);
    const int inner_id = outer_id + 1;
    manager.mixed_filaments().front().inner_wall_filaments = {unsigned(inner_id)};
    MixedFilament& inner = manager.mixed_filaments().back();
    inner.distribution_mode = int(MixedFilament::LayerCycle);
    inner.gradient_component_ids = "2|3|11|12";
    inner.gradient_component_weights = "25/25/50/0";

    SECTION("inner mixture") {
        CHECK(GUI::wipe_tower_preview_filament_count({outer_id}, colors.size(), manager) == 4);
    }
    SECTION("directly painted mixture") {
        CHECK(GUI::wipe_tower_preview_filament_count({inner_id}, colors.size(), manager) == 3);
    }
}

TEST_CASE("Wipe tower preview preserves physical assignments and the empty-plate fallback", "[MixedFilament][WipeTowerPreview]")
{
    MixedFilamentManager manager;
    CHECK(GUI::wipe_tower_preview_filament_count({1, 1}, 3, manager) == 1);
    CHECK(GUI::wipe_tower_preview_filament_count({1, 2}, 3, manager) == 2);
    CHECK(GUI::wipe_tower_preview_filament_count({}, 3, manager) == 3);
    CHECK(GUI::wipe_tower_preview_filament_count({0, -1}, 3, manager) == 0);
}

TEST_CASE("base spectra retain cached measurements and load new bundled colors", "[MixedFilament][BaseColorSpectra]")
{
    struct ScopedSpectrumDirectories {
        const std::string previous_data = data_dir();
        const std::string previous_resources = resources_dir();
        const boost::filesystem::path temporary = boost::filesystem::temp_directory_path() /
            boost::filesystem::unique_path("c3d-spectrum-test-%%%%-%%%%-%%%%");
        const boost::filesystem::path cache = temporary / "data";
        const boost::filesystem::path bundled = temporary / "resources";

        ScopedSpectrumDirectories()
        {
            boost::filesystem::create_directories(cache / "filament_mixing");
            boost::filesystem::create_directories(bundled / "filament_mixing");
            set_data_dir(cache.string(), true);
            set_resources_dir(bundled.string());
            BaseColorSpectra::invalidate();
        }
        ~ScopedSpectrumDirectories()
        {
            set_data_dir(previous_data, true);
            set_resources_dir(previous_resources);
            BaseColorSpectra::invalidate();
            boost::system::error_code ignored;
            boost::filesystem::remove_all(temporary, ignored);
        }
    } directories;

    const auto spectral_hex = [](double reflectance) {
        ReflectanceSpectrum spectrum{};
        spectrum.fill(reflectance);
        return rgb_to_hex(lab_to_srgb(xyz_to_lab(reflectance_to_xyz(spectrum))));
    };
    const auto entry = [](const char *field, double reflectance) {
        // Deliberately stale metadata must never determine the spectral lookup key.
        return nlohmann::json{{field, "#112233"},
            {"spectrum", std::vector<double>(KM_SPECTRUM_POINTS, reflectance)}};
    };
    const auto write_spectra = [](const boost::filesystem::path &root, const nlohmann::json &entries) {
        boost::nowide::ofstream stream((root / "filament_mixing" / "base_color_spectra.json").string());
        stream << nlohmann::json{{"entries", entries}}.dump();
        stream.close();
        REQUIRE(stream.good());
    };
    write_spectra(directories.cache, nlohmann::json::array({entry("official_hex", 11.0)}));
    write_spectra(directories.bundled,
        nlohmann::json::array({entry("HEX", 22.0), entry("HEX", 33.0)}));

    ReflectanceSpectrum spectrum{};
    CHECK_FALSE(BaseColorSpectra::lookup_spectrum_by_color("#112233", spectrum));
    REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(spectral_hex(11.0), spectrum));
    CHECK(spectrum.front() == Approx(11.0));
    REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(spectral_hex(33.0), spectrum));
    CHECK(spectrum.front() == Approx(33.0));

    // Refreshes must change both the cached measurement and its lookup color.
    write_spectra(directories.cache, nlohmann::json::array({entry("HEX", 44.0)}));
    BaseColorSpectra::invalidate();
    CHECK_FALSE(BaseColorSpectra::lookup_spectrum_by_color(spectral_hex(11.0), spectrum));
    REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(spectral_hex(44.0), spectrum));
    CHECK(spectrum.front() == Approx(44.0));
    REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(spectral_hex(33.0), spectrum));
    CHECK(spectrum.front() == Approx(33.0));

    // Overlapping tolerance windows must not select an arbitrary product line.
    write_spectra(directories.cache, nlohmann::json::array({entry("HEX", 11.0)}));
    write_spectra(directories.bundled, nlohmann::json::array({entry("HEX", 12.0)}));
    BaseColorSpectra::invalidate();
    const std::string between = spectral_hex(11.5);
    REQUIRE(between != spectral_hex(11.0));
    REQUIRE(between != spectral_hex(12.0));
    CHECK_FALSE(BaseColorSpectra::lookup_spectrum_by_color(between, spectrum));
    REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(spectral_hex(12.0), spectrum));
    CHECK(spectrum.front() == Approx(12.0));
}

TEST_CASE("double wall optical composition preserves endpoints and linear-light mixing", "[MixedFilament][DoubleWall]")
{
    CHECK(double_wall_composite_hex("#FF0000", "#0000FF", 0.0) == "#FF0000");
    CHECK(double_wall_composite_hex("#FF0000", "#0000FF", 1.0) == "#0000FF");
    CHECK(double_wall_composite_hex("#000000", "#FFFFFF", 0.5) == "#BCBCBC");
    CHECK(double_wall_composite_hex("invalid", "#FFFFFF", 0.5).empty());

    for (ColorDecomposeRecipeMode mode : {ColorDecomposeRecipeMode::CMYW, ColorDecomposeRecipeMode::RYBW}) {
        for (const auto& base : double_wall_base_specs(mode)) {
            const double thin = double_wall_transmittance(base.seed_hex, 0.1);
            const double thick = double_wall_transmittance(base.seed_hex, 0.3);
            CAPTURE(base.seed_hex);
            CHECK(double_wall_transmittance(base.seed_hex, 0.0) == 1.0);
            CHECK(thick > 0.0);
            CHECK(thick < thin);
            CHECK(thin < 1.0);
        }
    }
}

TEST_CASE("erasing a deleted mixed row preserves repaired inner wall slots", "[MixedFilament]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors); // unrelated visible row, slot 3
    manager.add_custom_filament(2, 2, 0, colors); // owner, slot 4
    manager.add_custom_filament(1, 2, 50, colors); // hidden inner mix, slot 5
    auto &rows = manager.mixed_filaments();
    rows[1].inner_wall_filaments = {5};
    rows[2].internal = true;
    rows[2].inner_wall_owner_stable_id = rows[1].stable_id;
    const uint64_t helper_stable_id = rows[2].stable_id;

    rows.front().deleted = true;
    rows.front().enabled = false;
    REQUIRE_FALSE(rows.front().occupies_virtual_slot());
    REQUIRE(manager.repair_inner_wall_links(colors.size()));
    REQUIRE(manager.resolve_inner_wall_filament(3, colors.size(), 0) == 4);

    // Deleted rows already have no slot. Physically removing the tombstone
    // must not decrement the repaired override a second time.
    rows.erase(rows.begin());
    REQUIRE(manager.resolve_inner_wall_filament(3, colors.size(), 0) == 4);
    const MixedFilament *inner = manager.mixed_filament_from_id(4, colors.size());
    REQUIRE(inner != nullptr);
    REQUIRE(inner->stable_id == helper_stable_id);
    REQUIRE_FALSE(manager.repair_inner_wall_links(colors.size()));
}

TEST_CASE("double wall color refresh changes only the owner's preview and preserves inner links",
          "[MixedFilament][DoubleWall][DoubleWallColorChange]")
{
    const std::vector<std::string> colors = {"#007AC1", "#FFFFFF", "#000000"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);  // Public two-wall owner, F4.
    manager.add_custom_filament(2, 3, 50, colors); // Hidden inner mixture, F5.
    manager.add_custom_filament(1, 2, 35, colors); // Ordinary public mixture, F6.
    auto& rows = manager.mixed_filaments();
    rows[0].inner_wall_filaments = {5};
    rows[1].internal = true;
    rows[1].inner_wall_owner_stable_id = rows[0].stable_id;
    const std::vector<uint64_t> stable_ids = {
        rows[0].stable_id, rows[1].stable_id, rows[2].stable_id};
    const std::string definitions = manager.serialize_custom_entries();

    const auto check_links = [&] {
        REQUIRE(manager.total_filaments(colors.size()) == 6);
        for (size_t i = 0; i < stable_ids.size(); ++i) {
            const auto* row = manager.mixed_filament_from_id(unsigned(colors.size() + i + 1), colors.size());
            REQUIRE(row != nullptr);
            CHECK(row->stable_id == stable_ids[i]);
        }
        CHECK(manager.serialize_custom_entries() == definitions);
        CHECK(manager.resolve_inner_wall_filament(4, colors.size(), 0) == 5);
        CHECK(manager.resolve_infill_filament(4, colors.size()) == 5);
        const auto* helper = manager.mixed_filament_from_id(5, colors.size());
        REQUIRE(helper != nullptr);
        CHECK(helper->internal);
        CHECK(helper->inner_wall_owner_stable_id == stable_ids[0]);
    };

    manager.set_outer_wall_thickness(0.1);
    manager.refresh_display_colors(colors);
    const auto original_colors = manager.display_colors();
    REQUIRE(original_colors.size() == 3);
    REQUIRE(original_colors[0] != original_colors[1]);
    check_links();

    manager.set_outer_wall_thickness(0.6);
    manager.refresh_display_colors(colors);
    const auto thicker_colors = manager.display_colors();
    REQUIRE(thicker_colors.size() == original_colors.size());
    CHECK(thicker_colors[0] != original_colors[0]);
    CHECK(thicker_colors[1] == original_colors[1]);
    CHECK(thicker_colors[2] == original_colors[2]);
    check_links();

    manager.refresh_display_colors(colors);
    CHECK(manager.display_colors() == thicker_colors);
    check_links();

    manager.set_outer_wall_thickness(0.1);
    manager.refresh_display_colors(colors);
    CHECK(manager.display_colors() == original_colors);
    check_links();
}

TEST_CASE("editing a public inner mixture updates every double wall reference in place",
          "[MixedFilament][DoubleWall][InnerWallReferences]")
{
    const std::vector<std::string> colors = {"#FFFFFF", "#00FFFF", "#FF0080", "#000000"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);  // First double wall, F5.
    manager.add_custom_filament(2, 3, 25, colors); // Shared public mixture, F6.
    manager.add_custom_filament(2, 2, 0, colors);  // Second double wall, F7.
    auto& rows = manager.mixed_filaments();
    rows[0].inner_wall_filaments = {6};
    rows[2].inner_wall_filaments = {6};
    const std::vector<uint64_t> stable_ids = {
        rows[0].stable_id, rows[1].stable_id, rows[2].stable_id};
    manager.set_outer_wall_thickness(0.1);
    manager.apply_gradient_settings(0, 0.04f, 0.16f, false);
    manager.refresh_display_colors(colors);
    const auto original_colors = manager.display_colors();
    REQUIRE(original_colors.size() == 3);
    REQUIRE(manager.resolve(6, colors.size(), 1) == 2);
    const std::string original_definitions = manager.serialize_custom_entries();

    // Both entry points edit this same row; neither appends a replacement nor
    // turns a public recipe into a helper owned by just one double wall.
    rows[1].component_a = 3;
    rows[1].component_b = 4;
    rows[1].mix_b_percent = 75;
    manager.apply_gradient_settings(0, 0.04f, 0.16f, false);
    manager.refresh_display_colors(colors);
    const auto edited_colors = manager.display_colors();
    REQUIRE(edited_colors.size() == original_colors.size());
    for (size_t i = 0; i < edited_colors.size(); ++i)
        CHECK(edited_colors[i] != original_colors[i]);

    const auto check_shared_recipe = [&](const MixedFilamentManager& current) {
        REQUIRE(current.mixed_filaments().size() == stable_ids.size());
        CHECK(current.total_filaments(colors.size()) == 7);
        CHECK(GUI::user_visible_filament_ids(colors.size(), current) ==
              std::vector<unsigned int>{1, 2, 3, 4, 5, 6, 7});
        for (size_t i = 0; i < stable_ids.size(); ++i) {
            const auto* row = current.mixed_filament_from_id(unsigned(colors.size() + i + 1), colors.size());
            REQUIRE(row != nullptr);
            CHECK(row->stable_id == stable_ids[i]);
            CHECK_FALSE(row->internal);
            CHECK(row->inner_wall_owner_stable_id == 0);
        }
        const auto* shared = current.mixed_filament_from_id(6, colors.size());
        REQUIRE(shared != nullptr);
        CHECK(shared->component_a == 3);
        CHECK(shared->component_b == 4);
        CHECK(shared->mix_b_percent == 75);
        CHECK(shared->inner_wall_filaments.empty());
        CHECK(current.display_colors() == edited_colors);
        for (unsigned int owner_id : {5u, 7u}) {
            CAPTURE(owner_id);
            REQUIRE(current.is_available(owner_id, colors.size()));
            CHECK(current.resolve(owner_id, colors.size(), 0) == (owner_id == 5 ? 1u : 2u));
            for (size_t inner_wall_index : {size_t(0), size_t(1), size_t(4)})
                CHECK(current.resolve_inner_wall_filament(owner_id, colors.size(), inner_wall_index) == 6);
            CHECK(current.resolve_infill_filament(owner_id, colors.size()) == 6);
            const ExpandedFilamentUsage usage = current.expand_filament_usage({owner_id}, colors.size());
            REQUIRE(usage.valid());
            const std::vector<unsigned int> expected_usage = owner_id == 5
                ? std::vector<unsigned int>{1, 3, 4} : std::vector<unsigned int>{2, 3, 4};
            CHECK(usage.physical_filament_ids == expected_usage);
            for (int layer = 0; layer < 8; ++layer) {
                const unsigned int expected = layer % 4 == 0 ? 3u : 4u;
                CHECK(current.resolve(6, colors.size(), layer) == expected);
                CHECK(current.resolve(current.resolve_inner_wall_filament(owner_id, colors.size(), 0),
                                      colors.size(), layer) == expected);
                CHECK(current.resolve(current.resolve_infill_filament(owner_id, colors.size()),
                                      colors.size(), layer) == expected);
            }
        }
    };
    CHECK_FALSE(manager.repair_inner_wall_links(colors.size()));
    check_shared_recipe(manager);
    const std::string definitions = manager.serialize_custom_entries();
    CHECK_FALSE(MixedFilamentManager::is_definitions_change_append_only(original_definitions, definitions));

    MixedFilamentManager loaded;
    loaded.set_outer_wall_thickness(manager.outer_wall_thickness());
    loaded.load_custom_entries(definitions, colors);
    loaded.apply_gradient_settings(0, 0.04f, 0.16f, false);
    CHECK_FALSE(loaded.repair_inner_wall_links(colors.size()));
    check_shared_recipe(loaded);
    CHECK(loaded.serialize_custom_entries() == definitions);
}

TEST_CASE("double wall color parameters participate in monitored config diffs",
          "[MixedFilament][DoubleWallColorChange][Config]")
{
    const std::string key = GENERATE("wall_sequence", "outer_wall_line_width", "inner_wall_line_width");
    CAPTURE(key);
    DynamicPrintConfig current = DynamicPrintConfig::full_print_config();
    current.set_key_value("wall_sequence", new ConfigOptionEnum<WallSequence>(WallSequence::InnerOuter));
    current.set_key_value("outer_wall_line_width",
                          new ConfigOptionFloatsOrPercents{FloatOrPercent(0.3, false)});
    current.set_key_value("inner_wall_line_width",
                          new ConfigOptionFloatsOrPercents{FloatOrPercent(0.4, false)});
    std::unique_ptr<DynamicPrintConfig> monitored(DynamicPrintConfig::new_from_defaults_keys(
        GUI::with_double_wall_color_parameters({"wall_loops"})));
    monitored->apply_only(current, monitored->keys());
    REQUIRE(monitored->diff(current).empty());

    if (key == "wall_sequence")
        current.set_key_value(key, new ConfigOptionEnum<WallSequence>(WallSequence::OuterInner));
    else
        current.set_key_value(key, new ConfigOptionFloatsOrPercents{FloatOrPercent(0.5, false)});

    // A missing whitelist entry produces an empty diff even though the full
    // profile changed. Exercise the same helper and diff direction as Plater.
    CHECK(monitored->diff(current) == std::vector<std::string>{key});
}

TEST_CASE("double wall color refresh survives sidebar definition reload",
          "[MixedFilament][DoubleWall][DoubleWallColorChange]")
{
    const std::vector<std::string> colors = {"#007AC1", "#FFFFFF", "#000000"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);  // Public owner, F4.
    manager.add_custom_filament(2, 3, 50, colors); // Hidden inner mixture, F5.
    manager.mixed_filaments()[0].inner_wall_filaments = {5};
    manager.mixed_filaments()[1].internal = true;
    const uint64_t owner_id = manager.mixed_filaments()[0].stable_id;
    const uint64_t helper_id = manager.mixed_filaments()[1].stable_id;
    manager.mixed_filaments()[1].inner_wall_owner_stable_id = owner_id;

    manager.set_outer_wall_thickness(0.3);
    manager.refresh_display_colors(colors);
    const auto original_colors = manager.display_colors();
    REQUIRE(original_colors.size() == 2);

    // The parameter update refreshes and serializes before the sidebar clears
    // and reloads its rows. Display colors are recomputed during loading.
    manager.set_outer_wall_thickness(0.4);
    manager.refresh_display_colors(colors);
    const auto updated_colors = manager.display_colors();
    REQUIRE(updated_colors.size() == original_colors.size());
    REQUIRE(updated_colors[0] != original_colors[0]);
    CHECK(updated_colors[1] == original_colors[1]);
    const std::string definitions = manager.serialize_custom_entries();
    manager.clear_custom_entries();
    REQUIRE(manager.mixed_filaments().empty());
    manager.load_custom_entries(definitions, colors);

    CHECK(manager.outer_wall_thickness() == Approx(0.4));
    CHECK(manager.display_colors() == updated_colors);
    CHECK(manager.serialize_custom_entries() == definitions);
    CHECK(manager.resolve_inner_wall_filament(4, colors.size(), 0) == 5);
    const auto* owner = manager.mixed_filament_from_id(4, colors.size());
    const auto* helper = manager.mixed_filament_from_id(5, colors.size());
    REQUIRE(owner != nullptr);
    REQUIRE(helper != nullptr);
    CHECK(owner->stable_id == owner_id);
    CHECK(helper->stable_id == helper_id);
    CHECK(helper->internal);
    CHECK(helper->inner_wall_owner_stable_id == owner_id);
}

TEST_CASE("double wall inner mixture edits preserve shared recipes until the parent accepts",
          "[MixedFilament][DoubleWall][InnerWallEditing]")
{
    const bool owns_old_helper = GENERATE(false, true);
    const bool accept_parent = GENERATE(false, true);
    CAPTURE(owns_old_helper, accept_parent);
    const std::vector<std::string> colors = {"#007AC1", "#FFFFFF", "#000000"};
    MixedFilamentManager live;
    live.set_outer_wall_thickness(0.1);
    live.add_custom_filament(2, 3, 25, colors); // Public shared mixture, F4.
    live.add_custom_filament(1, 1, 0, colors);  // Owner being edited, F5.
    live.add_custom_filament(1, 1, 0, colors);  // Another owner using F4, F6.
    const uint64_t owner_stable_id = live.mixed_filaments()[1].stable_id;
    unsigned int original_inner_id = 4;
    if (owns_old_helper) {
        live.add_custom_filament(2, 3, 25, colors); // Existing private inner mixture, F7.
        auto& old_helper = live.mixed_filaments().back();
        old_helper.internal = true;
        old_helper.inner_wall_owner_stable_id = owner_stable_id;
        original_inner_id = 7;
    }
    live.mixed_filaments()[1].inner_wall_filaments = {original_inner_id};
    live.mixed_filaments()[2].inner_wall_filaments = {4};
    live.repair_inner_wall_links(colors.size());
    live.refresh_display_colors(colors);
    const auto original_rows = live.mixed_filaments();
    const auto original_colors = live.display_colors();
    const std::string original_definitions = live.serialize_custom_entries();
    const unsigned int new_inner_id = unsigned(live.total_filaments(colors.size()) + 1);
    uint64_t new_inner_stable_id = 0;
    std::string edited_owner_color;

    {
        MixedFilamentManager staged = live;
        // A nested editor produces a replacement recipe. Parent confirmation
        // owns the commit; shared public rows are never edited in place.
        staged.add_custom_filament(2, 3, 75, colors);
        auto& replacement = staged.mixed_filaments().back();
        replacement.internal = true;
        replacement.inner_wall_owner_stable_id = owner_stable_id;
        new_inner_stable_id = replacement.stable_id;
        staged.mixed_filaments()[1].inner_wall_filaments = {new_inner_id};
        staged.repair_inner_wall_links(colors.size());
        CHECK_FALSE(staged.repair_inner_wall_links(colors.size()));
        staged.refresh_display_colors(colors);
        edited_owner_color = staged.mixed_filaments()[1].display_color;
        REQUIRE(edited_owner_color != original_rows[1].display_color);
        CHECK(staged.resolve_inner_wall_filament(5, colors.size(), 0) == new_inner_id);
        CHECK(staged.resolve_infill_filament(5, colors.size()) == new_inner_id);
        CHECK(staged.resolve_inner_wall_filament(6, colors.size(), 0) == 4);
        CHECK(staged.resolve_infill_filament(6, colors.size()) == 4);
        CHECK(staged.mixed_filaments()[0] == original_rows[0]);
        CHECK(staged.mixed_filaments()[2] == original_rows[2]);
        CHECK(staged.mixed_filaments()[0].display_color == original_rows[0].display_color);
        CHECK(staged.mixed_filaments()[2].display_color == original_rows[2].display_color);
        if (owns_old_helper)
            CHECK(staged.mixed_filaments()[3].inner_wall_owner_stable_id == owner_stable_id);
        REQUIRE(staged.serialize_custom_entries() != original_definitions);

        // Exercise repair, color refresh and serialization before cancellation,
        // so the draft contains real helper and reference changes.
        CHECK(live.serialize_custom_entries() == original_definitions);
        CHECK(live.display_colors() == original_colors);
        if (accept_parent)
            live = std::move(staged);
    }

    if (accept_parent) {
        const std::string saved = live.serialize_custom_entries();
        const auto saved_colors = live.display_colors();
        live.clear_custom_entries();
        REQUIRE(live.mixed_filaments().empty());
        live.load_custom_entries(saved, colors);
        CHECK_FALSE(live.repair_inner_wall_links(colors.size()));
        CHECK(live.serialize_custom_entries() == saved);
        CHECK(live.display_colors() == saved_colors);
        CHECK(live.mixed_filaments()[1].display_color == edited_owner_color);
        CHECK(live.resolve_inner_wall_filament(5, colors.size(), 0) == new_inner_id);
        CHECK(live.resolve_infill_filament(5, colors.size()) == new_inner_id);
        const auto* replacement = live.mixed_filament_from_id(new_inner_id, colors.size());
        REQUIRE(replacement != nullptr);
        CHECK(replacement->stable_id == new_inner_stable_id);
        CHECK(replacement->internal);
        CHECK(replacement->inner_wall_owner_stable_id == owner_stable_id);
        CHECK(replacement->mix_b_percent == 75);
    } else {
        CHECK(live.serialize_custom_entries() == original_definitions);
        CHECK(live.display_colors() == original_colors);
        CHECK(live.total_filaments(colors.size()) == colors.size() + original_rows.size());
        CHECK(live.mixed_filament_from_id(new_inner_id, colors.size()) == nullptr);
        CHECK(live.resolve_inner_wall_filament(5, colors.size(), 0) == original_inner_id);
        CHECK(live.resolve_infill_filament(5, colors.size()) == original_inner_id);
    }

    // Existing slots keep their identities across a private replacement, reload,
    // or discarded draft, including the shared mixture and its other owner.
    for (size_t i = 0; i < original_rows.size(); ++i) {
        const auto* row = live.mixed_filament_from_id(unsigned(colors.size() + i + 1), colors.size());
        REQUIRE(row != nullptr);
        CHECK(row->stable_id == original_rows[i].stable_id);
    }
    CHECK(live.mixed_filaments()[0] == original_rows[0]);
    CHECK_FALSE(live.mixed_filaments()[0].internal);
    CHECK(live.mixed_filaments()[0].display_color == original_rows[0].display_color);
    CHECK(live.mixed_filaments()[2] == original_rows[2]);
    CHECK(live.mixed_filaments()[2].display_color == original_rows[2].display_color);
    CHECK(live.resolve_inner_wall_filament(6, colors.size(), 0) == 4);
    CHECK(live.resolve_infill_filament(6, colors.size()) == 4);
}

TEST_CASE("private inner mixture labels follow their visible owners without changing recipe identity",
          "[MixedFilament][DoubleWall][PrivateInnerWall][PrivateInnerMixOrdinals]")
{
    const std::vector<std::string> colors = {"#FFFFFF", "#00FFFF", "#FF0080"};
    MixedFilamentManager manager;
    for (unsigned int i = 0; i < 8; ++i)
        manager.add_custom_filament(1, 2, 10 + i, colors);
    auto& rows = manager.mixed_filaments();
    // Public owners appear at F4, F7, F9; their helpers are deliberately stored
    // in a different order, at F8, F10, F5. Ordinary mixtures do not take M labels.
    rows[0].inner_wall_filaments = {8};
    rows[3].inner_wall_filaments = {10};
    rows[5].inner_wall_filaments = {5};
    rows[4].internal = rows[6].internal = rows[1].internal = true;
    rows[4].inner_wall_owner_stable_id = rows[0].stable_id;
    rows[6].inner_wall_owner_stable_id = rows[3].stable_id;
    rows[1].inner_wall_owner_stable_id = rows[5].stable_id;
    const std::vector<uint64_t> owner_ids = {rows[0].stable_id, rows[3].stable_id, rows[5].stable_id};
    const std::vector<uint64_t> helper_ids = {rows[4].stable_id, rows[6].stable_id, rows[1].stable_id};
    const auto check_labels = [&](const MixedFilamentManager& actual,
                                  const std::unordered_map<unsigned int, unsigned int>& expected) {
        const auto before = actual.mixed_filaments();
        MixedFilamentManager saved_copy = actual;
        const std::string saved = saved_copy.serialize_custom_entries();
        CHECK(GUI::private_inner_mix_ordinals(colors.size(), actual) == expected);
        CHECK(actual.mixed_filaments() == before);
        MixedFilamentManager after_copy = actual;
        CHECK(after_copy.serialize_custom_entries() == saved);
    };
    check_labels(manager, {{8, 1}, {10, 2}, {5, 3}});

    SECTION("switching to another inner material retains the owner's private label") {
        rows[0].inner_wall_filaments = {2};
        rows[3].inner_wall_filaments = {6};
        CHECK_FALSE(manager.repair_inner_wall_links(colors.size()));
        check_labels(manager, {{8, 1}, {10, 2}, {5, 3}});
        MixedFilamentManager loaded;
        loaded.load_custom_entries(manager.serialize_custom_entries(), colors);
        check_labels(loaded, {{8, 1}, {10, 2}, {5, 3}});
        CHECK(loaded.resolve_inner_wall_filament(4, colors.size(), 0) == 2);
        CHECK(loaded.resolve_inner_wall_filament(7, colors.size(), 0) == 6);
    }
    SECTION("normalizing real IDs keeps owner labels and persisted ownership") {
        REQUIRE_FALSE(manager.normalize_visible_filament_order(colors.size()).empty());
        check_labels(manager, {{10, 1}, {11, 2}, {9, 3}});
        const std::string saved = manager.serialize_custom_entries();
        MixedFilamentManager loaded;
        loaded.load_custom_entries(saved, colors);
        CHECK(loaded.serialize_custom_entries() == saved);
        check_labels(loaded, {{10, 1}, {11, 2}, {9, 3}});
        for (size_t i = 0; i < owner_ids.size(); ++i) {
            const unsigned int helper_id = loaded.owned_inner_wall_filament_id(owner_ids[i], colors.size());
            const MixedFilament* helper = loaded.mixed_filament_from_id(helper_id, colors.size());
            REQUIRE(helper != nullptr);
            CHECK(helper->stable_id == helper_ids[i]);
            CHECK(helper->inner_wall_owner_stable_id == owner_ids[i]);
        }
    }
    SECTION("reordering owners changes only their display sequence") {
        std::swap(rows[0], rows[5]);
        check_labels(manager, {{5, 1}, {10, 2}, {8, 3}});
        CHECK(manager.owned_inner_wall_filament_id(owner_ids[0], colors.size()) == 8);
        CHECK(manager.owned_inner_wall_filament_id(owner_ids[2], colors.size()) == 5);
    }
    SECTION("deleting an owner closes the label gap after the normal real ID remap") {
        rows[0].deleted = rows[4].deleted = true;
        rows[0].enabled = rows[4].enabled = false;
        manager.remap_inner_wall_filaments({1, 2, 3, 0, 4, 5, 6, 0, 7, 8, 9});
        check_labels(manager, {{8, 1}, {4, 2}});
        CHECK(manager.owned_inner_wall_filament_id(owner_ids[0], colors.size()) == 0);
        REQUIRE(manager.mixed_filament_from_id(8, colors.size()) != nullptr);
        REQUIRE(manager.mixed_filament_from_id(4, colors.size()) != nullptr);
        CHECK(manager.mixed_filament_from_id(8, colors.size())->stable_id == helper_ids[1]);
        CHECK(manager.mixed_filament_from_id(4, colors.size())->stable_id == helper_ids[2]);
        MixedFilamentManager loaded;
        loaded.load_custom_entries(manager.serialize_custom_entries(), colors);
        check_labels(loaded, {{8, 1}, {4, 2}});
    }
    SECTION("invalid rows that still occupy slots retain their display sequence") {
        rows[0].component_a = 0;
        rows[0].enabled = false;
        rows[4].component_a = 0;
        rows[4].enabled = false;
        REQUIRE(rows[0].occupies_virtual_slot());
        REQUIRE(rows[4].occupies_virtual_slot());
        check_labels(manager, {{8, 1}, {10, 2}, {5, 3}});
    }
    SECTION("hidden owners do not consume a display number") {
        rows[0].internal = true;
        check_labels(manager, {{10, 1}, {5, 2}});
    }
    SECTION("disabled owners without a slot do not consume a display number") {
        rows[0].enabled = false;
        REQUIRE_FALSE(rows[0].occupies_virtual_slot());
        check_labels(manager, {{9, 1}, {4, 2}});
    }
}

TEST_CASE("private inner mixtures remain selectable after switching and saving their owner",
          "[MixedFilament][DoubleWall][InnerWallReferences][PrivateInnerWall]")
{
    const unsigned int alternative = GENERATE(2u, 6u);
    CAPTURE(alternative);
    const std::vector<std::string> colors = {"#FFFFFF", "#00FFFF", "#FF0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);  // Owner F4.
    manager.add_custom_filament(2, 3, 25, colors); // Its private M1, virtual F5.
    manager.add_custom_filament(1, 3, 60, colors); // Public alternative F6.
    auto& rows = manager.mixed_filaments();
    const uint64_t owner_stable_id = rows[0].stable_id;
    const uint64_t helper_stable_id = rows[1].stable_id;
    rows[0].inner_wall_filaments = {5};
    rows[1].internal = true;
    rows[1].inner_wall_owner_stable_id = owner_stable_id;
    REQUIRE(manager.owned_inner_wall_filament_id(owner_stable_id, colors.size()) == 5);

    rows[0].inner_wall_filaments = {alternative};
    CHECK_FALSE(manager.repair_inner_wall_links(colors.size()));
    manager.refresh_display_colors(colors);
    CHECK(manager.resolve_inner_wall_filament(4, colors.size(), 0) == alternative);
    CHECK(manager.owned_inner_wall_filament_id(owner_stable_id, colors.size()) == 5);
    CHECK(rows[1].inner_wall_owner_stable_id == owner_stable_id);
    const std::string saved = manager.serialize_custom_entries();

    MixedFilamentManager loaded;
    loaded.load_custom_entries(saved, colors);
    REQUIRE_FALSE(loaded.repair_inner_wall_links(colors.size()));
    CHECK(loaded.serialize_custom_entries() == saved);
    CHECK(loaded.resolve_inner_wall_filament(4, colors.size(), 0) == alternative);
    const unsigned int restored_helper_id = loaded.owned_inner_wall_filament_id(owner_stable_id, colors.size());
    REQUIRE(restored_helper_id == 5);
    const MixedFilament* helper = loaded.mixed_filament_from_id(restored_helper_id, colors.size());
    REQUIRE(helper != nullptr);
    CHECK(helper->stable_id == helper_stable_id);
    CHECK(helper->mix_b_percent == 25);
    CHECK(helper->internal);
    CHECK(GUI::user_visible_filament_ids(colors.size(), loaded) ==
          std::vector<unsigned int>{1, 2, 3, 4, 6});

    // Selecting another material did not discard M1: it can be edited and
    // selected again without changing the shared alternative's definition.
    const MixedFilament public_before = loaded.mixed_filaments()[2];
    const std::string owner_color_before = loaded.mixed_filaments()[0].display_color;
    loaded.mixed_filaments()[1].mix_b_percent = 75;
    loaded.refresh_display_colors(colors);
    CHECK(loaded.mixed_filaments()[0].display_color == owner_color_before);
    loaded.mixed_filaments()[0].inner_wall_filaments = {restored_helper_id};
    loaded.apply_gradient_settings(0, 0.04f, 0.16f, false);
    loaded.refresh_display_colors(colors);
    CHECK_FALSE(loaded.repair_inner_wall_links(colors.size()));
    CHECK(loaded.resolve_inner_wall_filament(4, colors.size(), 0) == restored_helper_id);
    CHECK(loaded.resolve_infill_filament(4, colors.size()) == restored_helper_id);
    CHECK(loaded.mixed_filaments()[1].stable_id == helper_stable_id);
    CHECK(loaded.mixed_filaments()[1].inner_wall_owner_stable_id == owner_stable_id);
    CHECK(loaded.mixed_filaments()[2].component_a == public_before.component_a);
    CHECK(loaded.mixed_filaments()[2].component_b == public_before.component_b);
    CHECK(loaded.mixed_filaments()[2].mix_b_percent == public_before.mix_b_percent);
    for (int layer = 0; layer < 8; ++layer)
        CHECK(loaded.resolve(restored_helper_id, colors.size(), layer) == (layer % 4 == 0 ? 2u : 3u));
}

TEST_CASE("identical private inner mixtures belong to independent double wall owners",
          "[MixedFilament][DoubleWall][InnerWallReferences][PrivateInnerWall]")
{
    const std::vector<std::string> colors = {"#FFFFFF", "#00FFFF", "#FF0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);  // First owner F4.
    manager.add_custom_filament(2, 3, 25, colors); // First owner's M1, F5.
    manager.add_custom_filament(1, 1, 0, colors);  // Second owner F6.
    manager.add_custom_filament(2, 3, 25, colors); // Second owner's M1, F7.
    auto& rows = manager.mixed_filaments();
    const uint64_t first_owner = rows[0].stable_id;
    const uint64_t second_owner = rows[2].stable_id;
    rows[0].inner_wall_filaments = {5};
    rows[2].inner_wall_filaments = {7};
    rows[1].internal = rows[3].internal = true;
    rows[1].inner_wall_owner_stable_id = first_owner;
    rows[3].inner_wall_owner_stable_id = second_owner;
    manager.set_outer_wall_thickness(0.1);
    manager.refresh_display_colors(colors);
    REQUIRE(rows[0].display_color == rows[2].display_color);
    const std::string second_owner_color = rows[2].display_color;
    rows[1].mix_b_percent = 75;
    manager.refresh_display_colors(colors);
    CHECK(rows[0].display_color != second_owner_color);
    CHECK(rows[2].display_color == second_owner_color);
    CHECK(rows[3].mix_b_percent == 25);

    // A stale or forged cross-owner selection must not transfer ownership.
    rows[2].inner_wall_filaments = {5};
    CHECK_FALSE(manager.is_available(6, colors.size()));
    REQUIRE(manager.repair_inner_wall_links(colors.size()));
    CHECK(rows[2].inner_wall_filaments == std::vector<unsigned int>{7});
    CHECK(rows[1].inner_wall_owner_stable_id == first_owner);
    CHECK(rows[3].inner_wall_owner_stable_id == second_owner);
    CHECK_FALSE(manager.repair_inner_wall_links(colors.size()));

    MixedFilamentManager loaded;
    loaded.load_custom_entries(manager.serialize_custom_entries(), colors);
    CHECK_FALSE(loaded.repair_inner_wall_links(colors.size()));
    CHECK(loaded.owned_inner_wall_filament_id(first_owner, colors.size()) == 5);
    CHECK(loaded.owned_inner_wall_filament_id(second_owner, colors.size()) == 7);
    CHECK(loaded.mixed_filaments()[1].mix_b_percent == 75);
    CHECK(loaded.mixed_filaments()[3].mix_b_percent == 25);
    CHECK(loaded.mixed_filaments()[1].stable_id != loaded.mixed_filaments()[3].stable_id);
}

TEST_CASE("deleting an owner removes its unselected private mixture without affecting another owner",
          "[MixedFilament][DoubleWall][InnerWallReferences][PrivateInnerWall]")
{
    const std::vector<std::string> colors = {"#FFFFFF", "#00FFFF", "#FF0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);  // Deleted owner F4.
    manager.add_custom_filament(2, 3, 25, colors); // Deleted owner's M1, F5.
    manager.add_custom_filament(1, 1, 0, colors);  // Surviving owner F6.
    manager.add_custom_filament(2, 3, 25, colors); // Surviving owner's M1, F7.
    auto& rows = manager.mixed_filaments();
    const uint64_t deleted_owner = rows[0].stable_id;
    const uint64_t surviving_owner = rows[2].stable_id;
    const uint64_t surviving_helper = rows[3].stable_id;
    rows[0].inner_wall_filaments = {2}; // The owner's private mixture is unselected.
    rows[2].inner_wall_filaments = {7};
    rows[1].internal = rows[3].internal = true;
    rows[1].inner_wall_owner_stable_id = deleted_owner;
    rows[3].inner_wall_owner_stable_id = surviving_owner;
    REQUIRE_FALSE(manager.repair_inner_wall_links(colors.size()));

    // Deleting the parent and helper is one UI transaction, followed by the
    // same virtual-ID remap used for painted model regions.
    rows[0].deleted = rows[1].deleted = true;
    rows[0].enabled = rows[1].enabled = false;
    manager.remap_inner_wall_filaments({1, 2, 3, 0, 0, 4, 5});
    CHECK_FALSE(manager.repair_inner_wall_links(colors.size()));
    CHECK(manager.owned_inner_wall_filament_id(deleted_owner, colors.size()) == 0);
    CHECK(manager.owned_inner_wall_filament_id(surviving_owner, colors.size()) == 5);
    CHECK(manager.resolve_inner_wall_filament(4, colors.size(), 0) == 5);
    REQUIRE(manager.mixed_filament_from_id(5, colors.size()) != nullptr);
    CHECK(manager.mixed_filament_from_id(5, colors.size())->stable_id == surviving_helper);

    MixedFilamentManager loaded;
    loaded.load_custom_entries(manager.serialize_custom_entries(), colors);
    CHECK_FALSE(loaded.repair_inner_wall_links(colors.size()));
    CHECK(loaded.owned_inner_wall_filament_id(deleted_owner, colors.size()) == 0);
    CHECK(loaded.owned_inner_wall_filament_id(surviving_owner, colors.size()) == 5);
    CHECK(loaded.resolve_inner_wall_filament(4, colors.size(), 0) == 5);
    CHECK(GUI::user_visible_filament_ids(colors.size(), loaded) ==
          std::vector<unsigned int>{1, 2, 3, 4});
    REQUIRE(loaded.mixed_filaments().size() == 4);
    CHECK(loaded.mixed_filaments()[0].deleted);
    CHECK(loaded.mixed_filaments()[1].deleted);
}

TEST_CASE("visible filament numbering stays consecutive after repeated decomposition and appends",
          "[MixedFilament][DoubleWall][VisibleFilamentOrder]")
{
    const std::vector<std::string> colors = {"#FFFFFF", "#00FFFF", "#FF0080", "#FFFF00"};
    MixedFilamentManager manager;
    std::vector<uint64_t> owners;
    std::vector<uint64_t> helpers;
    for (unsigned int decomposition = 0; decomposition < 3; ++decomposition) {
        manager.add_custom_filament(1, 1, 0, colors);
        manager.add_custom_filament(2, 3, 25 + 25 * decomposition, colors);
        auto& rows = manager.mixed_filaments();
        MixedFilament& owner = rows[rows.size() - 2];
        MixedFilament& helper = rows.back();
        owners.push_back(owner.stable_id);
        helpers.push_back(helper.stable_id);
        helper.internal = true;
        helper.inner_wall_owner_stable_id = owner.stable_id;
        owner.inner_wall_filaments = {unsigned(manager.total_filaments(colors.size()))};
        const MixedFilamentManager before = manager;
        const auto remap = manager.normalize_visible_filament_order(colors.size());
        if (decomposition == 0)
            CHECK(remap.empty());
        else {
            REQUIRE(remap.size() == before.total_filaments(colors.size()));
            for (unsigned int id = 1; id <= remap.size(); ++id) {
                CAPTURE(decomposition, id);
                if (id <= colors.size())
                    CHECK(remap[id - 1] == id);
                else {
                    REQUIRE(manager.mixed_filament_from_id(remap[id - 1], colors.size()) != nullptr);
                    CHECK(manager.mixed_filament_from_id(remap[id - 1], colors.size())->stable_id ==
                          before.mixed_filament_from_id(id, colors.size())->stable_id);
                }
            }
        }
        std::vector<unsigned int> visible(colors.size() + owners.size());
        std::iota(visible.begin(), visible.end(), 1u);
        CHECK(GUI::user_visible_filament_ids(colors.size(), manager) == visible);
        for (size_t i = 0; i < owners.size(); ++i) {
            const unsigned int owner_id = unsigned(colors.size() + i + 1);
            const unsigned int helper_id = manager.owned_inner_wall_filament_id(owners[i], colors.size());
            REQUIRE(helper_id > visible.size());
            CHECK(manager.mixed_filament_from_id(owner_id, colors.size())->stable_id == owners[i]);
            CHECK(manager.mixed_filament_from_id(helper_id, colors.size())->stable_id == helpers[i]);
            CHECK(manager.resolve_inner_wall_filament(owner_id, colors.size(), 0) == helper_id);
        }
        CHECK(manager.normalize_visible_filament_order(colors.size()).empty());
    }

    // A later ordinary mixture belongs before the private M1 rows as well.
    manager.add_custom_filament(2, 4, 50, colors);
    const uint64_t shared_stable_id = manager.mixed_filaments().back().stable_id;
    CHECK(manager.normalize_visible_filament_order(colors.size()) ==
          std::vector<unsigned int>{1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 8});
    CHECK(GUI::user_visible_filament_ids(colors.size(), manager) ==
          std::vector<unsigned int>{1, 2, 3, 4, 5, 6, 7, 8});
    REQUIRE(manager.mixed_filament_from_id(8, colors.size()) != nullptr);
    CHECK(manager.mixed_filament_from_id(8, colors.size())->stable_id == shared_stable_id);
    manager.mixed_filaments().front().inner_wall_filaments = {8};
    manager.refresh_display_colors(colors);
    CHECK_FALSE(manager.repair_inner_wall_links(colors.size()));

    // An unselected private mixture remains owned through a project round trip.
    const std::string saved = manager.serialize_custom_entries();
    MixedFilamentManager loaded;
    loaded.load_custom_entries(saved, colors);
    CHECK(loaded.serialize_custom_entries() == saved);
    CHECK(loaded.normalize_visible_filament_order(colors.size()).empty());
    CHECK_FALSE(loaded.repair_inner_wall_links(colors.size()));
    CHECK(loaded.resolve_inner_wall_filament(5, colors.size(), 0) == 8);
    const unsigned int restored = loaded.owned_inner_wall_filament_id(owners.front(), colors.size());
    REQUIRE(restored == 9);
    REQUIRE(loaded.mixed_filament_from_id(restored, colors.size()) != nullptr);
    CHECK(loaded.mixed_filament_from_id(restored, colors.size())->stable_id == helpers.front());
    loaded.mixed_filaments().front().inner_wall_filaments = {restored};
    CHECK(loaded.resolve_inner_wall_filament(5, colors.size(), 0) == restored);
    CHECK(loaded.resolve_infill_filament(5, colors.size()) == restored);
}

TEST_CASE("visible filament normalization preserves invalid rows and remaps each reference once",
          "[MixedFilament][InnerWallReferences][VisibleFilamentOrder]")
{
    const std::vector<std::string> colors = {"#FFFFFF", "#00FFFF", "#FF0080"};
    MixedFilamentManager manager;
    for (unsigned int i = 0; i < 10; ++i)
        manager.add_custom_filament(1, 2, 10 + i, colors);
    auto& rows = manager.mixed_filaments();
    rows[1].internal = true;                         // F5, available helper.
    rows[1].inner_wall_owner_stable_id = rows[0].stable_id;
    rows[2].enabled = false;                         // Disabled complete public, no slot.
    rows[3].internal = rows[3].deleted = true;        // Deleted helper, no slot.
    rows[4].component_a = 99;                        // F6, invalid physical reference.
    rows[5].component_a = 0; rows[5].enabled = false; // F7, missing public, retained slot.
    rows[6].internal = true; rows[6].enabled = false; // Disabled complete helper, no slot.
    rows[7].internal = true; rows[7].component_a = 0; // F8, missing helper, retained slot.
    rows[7].enabled = false;
    rows[7].inner_wall_owner_stable_id = rows[8].stable_id;
    rows[9].deleted = true;                          // Deleted public, no slot.
    rows[0].inner_wall_filaments = {5, 8, 9, 0, 2, MixedFilament::MissingInnerWallFilament, 1234};
    rows[4].inner_wall_filaments = {5, 7};
    rows[8].inner_wall_filaments = {8};
    rows[9].inner_wall_filaments = {6};
    const std::vector<MixedFilament> before = rows;
    const auto remap = manager.normalize_visible_filament_order(colors.size());
    REQUIRE(remap == std::vector<unsigned int>{1, 2, 3, 4, 8, 5, 6, 9, 7});
    CHECK(GUI::user_visible_filament_ids(colors.size(), manager) ==
          std::vector<unsigned int>{1, 2, 3, 4, 5, 6, 7});

    for (MixedFilament expected : before) {
        for (unsigned int& inner_id : expected.inner_wall_filaments)
            if (inner_id > 0 && inner_id <= remap.size())
                inner_id = remap[inner_id - 1];
        const auto actual = std::find_if(rows.begin(), rows.end(), [&](const MixedFilament& row) {
            return row.stable_id == expected.stable_id;
        });
        REQUIRE(actual != rows.end());
        CAPTURE(expected.stable_id);
        CHECK(*actual == expected);
        CHECK(actual->internal == expected.internal);
        CHECK(actual->display_color == expected.display_color);
    }
    CHECK(rows.front().inner_wall_filaments ==
          std::vector<unsigned int>{8, 9, 7, 0, 2, MixedFilament::MissingInnerWallFilament, 1234});
    CHECK(rows.front().enabled); // Normalization must not perform availability repair.
    CHECK(manager.normalize_visible_filament_order(colors.size()).empty());
}

TEST_CASE("visible filament normalization does not mutate layouts whose allocated IDs are unchanged",
          "[MixedFilament][VisibleFilamentOrder]")
{
    const std::vector<std::string> colors = {"#FFFFFF", "#00FFFF"};
    MixedFilamentManager manager;
    SECTION("empty list") {}
    SECTION("all public") {
        manager.add_custom_filament(1, 2, 50, colors);
        manager.add_custom_filament(1, 2, 25, colors);
    }
    SECTION("only hidden rows") {
        manager.add_custom_filament(1, 2, 50, colors);
        manager.mixed_filaments().back().internal = true;
    }
    SECTION("only unallocated public rows follow the helper") {
        manager.add_custom_filament(1, 1, 0, colors);
        manager.add_custom_filament(1, 2, 50, colors);
        manager.add_custom_filament(1, 2, 25, colors);
        manager.add_custom_filament(1, 2, 75, colors);
        manager.mixed_filaments()[0].inner_wall_filaments = {4};
        manager.mixed_filaments()[1].internal = true;
        manager.mixed_filaments()[1].inner_wall_owner_stable_id = manager.mixed_filaments()[0].stable_id;
        manager.mixed_filaments()[2].enabled = false;
        manager.mixed_filaments()[3].deleted = true;
    }
    const auto before = manager.mixed_filaments();
    const auto* original_data = manager.mixed_filaments().data();
    CHECK(manager.normalize_visible_filament_order(colors.size()).empty());
    CHECK(manager.mixed_filaments() == before);
    CHECK(manager.mixed_filaments().data() == original_data);
    MixedFilamentManager empty;
    CHECK(empty.normalize_visible_filament_order(0).empty());
}

TEST_CASE("visible filament permutation preserves model painting recipe identity",
          "[MixedFilament][FilamentMap][VisibleFilamentOrder]")
{
    const std::vector<std::string> colors = {"#FFFFFF", "#00FFFF", "#FF0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);  // Owner F4.
    manager.add_custom_filament(2, 3, 25, colors); // Helper F5.
    manager.add_custom_filament(1, 1, 0, colors);  // Owner F6.
    manager.add_custom_filament(2, 3, 75, colors); // Helper F7.
    manager.add_custom_filament(1, 3, 50, colors); // Public mixture F8.
    auto& rows = manager.mixed_filaments();
    rows[0].inner_wall_filaments = {5};
    rows[2].inner_wall_filaments = {7};
    rows[1].internal = rows[3].internal = true;
    rows[1].inner_wall_owner_stable_id = rows[0].stable_id;
    rows[3].inner_wall_owner_stable_id = rows[2].stable_id;
    const MixedFilamentManager before = manager;
    const auto remap = manager.normalize_visible_filament_order(colors.size());
    REQUIRE(remap == std::vector<unsigned int>{1, 2, 3, 4, 7, 5, 8, 6});

    indexed_triangle_set mesh;
    mesh.vertices = {Vec3f(0, 0, 0), Vec3f(10, 0, 0), Vec3f(0, 10, 0)};
    mesh.indices.emplace_back(0, 1, 2);
    Model model;
    ModelVolume* volume = model.add_object()->add_volume(TriangleMesh(mesh));
    for (unsigned int old_id = 1; old_id <= remap.size(); ++old_id) {
        CAPTURE(old_id);
        TriangleSelector painted(volume->mesh());
        painted.set_facet(0, EnforcerBlockerType(old_id));
        volume->mmu_segmentation_facets.set(painted);
        volume->remap_mmu_painting_states(remap);
        const std::string actual_paint = volume->mmu_segmentation_facets.get_triangle_as_string(0);
        painted.set_facet(0, EnforcerBlockerType(remap[old_id - 1]));
        volume->mmu_segmentation_facets.set(painted);
        CHECK(actual_paint == volume->mmu_segmentation_facets.get_triangle_as_string(0));
        if (old_id > colors.size())
            CHECK(before.mixed_filament_from_id(old_id, colors.size())->stable_id ==
                  manager.mixed_filament_from_id(remap[old_id - 1], colors.size())->stable_id);
        for (int layer = 0; layer < 8; ++layer)
            CHECK(before.resolve(old_id, colors.size(), layer) ==
                  manager.resolve(remap[old_id - 1], colors.size(), layer));
    }
}

TEST_CASE("double wall recommendations work with two colors and match stored previews",
          "[MixedFilament][DoubleWall][DoubleWallRecommendations]")
{
    const double thickness = GENERATE(0.1, 0.4);
    CAPTURE(thickness);
    const std::vector<std::string> colors = {"#FFFFFF", "#000000"};
    const auto recommendations = recommend_double_wall_colors(colors, {"PLA", "PLA"}, thickness);
    REQUIRE_FALSE(recommendations.empty());
    const auto& recipe = recommendations.front();
    REQUIRE(recipe.inner_components.size() == 2);
    REQUIRE(recipe.inner_ratios.size() == 2);

    // Save the recommendation as the same public outer row and private inner
    // mixture used by the dialog, then let the manager calculate both colors.
    MixedFilamentManager manager;
    manager.set_outer_wall_thickness(thickness);
    manager.add_custom_filament(recipe.outer_filament, recipe.outer_filament, 0, colors);
    manager.add_custom_filament(recipe.inner_components[0], recipe.inner_components[1],
                                recipe.inner_ratios[1], colors);
    manager.mixed_filaments()[0].inner_wall_filaments = {4};
    manager.mixed_filaments()[1].internal = true;
    manager.mixed_filaments()[1].inner_wall_owner_stable_id = manager.mixed_filaments()[0].stable_id;
    manager.refresh_display_colors(colors);
    CHECK(manager.mixed_filaments()[0].display_color == recipe.display_color);
    CHECK(manager.mixed_filaments()[1].display_color == recipe.inner_color);
}

TEST_CASE("double wall recommendations retain valid material slots and obey a deterministic limit",
          "[MixedFilament][DoubleWall][DoubleWallRecommendations]")
{
    const std::vector<std::string> colors = {
        "#007AC1", "#FF0000", "#FFFFFF", "#000000", "#00FF00", "#888888"};
    const std::vector<std::string> types = {"PLA", "PETG", "PLA", "PLA-S", "PETG", "PETG-S"};
    const auto recommendations = recommend_double_wall_colors(colors, types, 0.2, 3);
    const auto repeated = recommend_double_wall_colors(colors, types, 0.2, 3);
    REQUIRE_FALSE(recommendations.empty());
    CHECK(recommendations.size() <= 3);
    REQUIRE(repeated.size() == recommendations.size());
    for (size_t i = 0; i < recommendations.size(); ++i) {
        CAPTURE(i);
        const auto& recipe = recommendations[i];
        const auto& again = repeated[i];
        CHECK(std::tie(recipe.outer_filament, recipe.inner_components, recipe.inner_ratios,
                       recipe.inner_color, recipe.display_color) ==
              std::tie(again.outer_filament, again.inner_components, again.inner_ratios,
                       again.inner_color, again.display_color));
        REQUIRE(recipe.outer_filament >= 1);
        REQUIRE(recipe.outer_filament <= colors.size());
        CHECK(types[recipe.outer_filament - 1].find("-S") == std::string::npos);
        REQUIRE(recipe.inner_components.size() >= 2);
        REQUIRE(recipe.inner_components.size() == recipe.inner_ratios.size());
        CHECK(std::accumulate(recipe.inner_ratios.begin(), recipe.inner_ratios.end(), 0) == 100);
        for (size_t j = 0; j < recipe.inner_components.size(); ++j) {
            const unsigned int inner = recipe.inner_components[j];
            REQUIRE(inner >= 1);
            REQUIRE(inner <= colors.size());
            CHECK(types[inner - 1] == types[recipe.outer_filament - 1]);
            CHECK(recipe.inner_ratios[j] > 0);
        }
    }
}

TEST_CASE("double wall recommendations reject inputs without a usable mixture",
          "[MixedFilament][DoubleWall][DoubleWallRecommendations]")
{
    CHECK(recommend_double_wall_colors({}, {}, 0.3).empty());
    CHECK(recommend_double_wall_colors({"#FFFFFF"}, {}, 0.3).empty());
    CHECK(recommend_double_wall_colors({"#ffffff", "FFFFFF"}, {}, 0.3).empty());
    CHECK(recommend_double_wall_colors({"invalid", "#GGGGGG", "#FF", "#FFFFFF"}, {}, 0.3).empty());
    CHECK(recommend_double_wall_colors({"#FF0000", "#0000FF"}, {"PLA", "PETG"}, 0.3).empty());
    CHECK(recommend_double_wall_colors({"#FF0000", "#0000FF"}, {"PLA-S", "PLA-S"}, 0.3).empty());
    CHECK(recommend_double_wall_colors({"#FFFFFF", "#000000"}, {"PLA", "PLA"}, 0.3, 0).empty());
}

TEST_CASE("three-color wall recommendations include balanced and dominant inner recipes",
          "[MixedFilament][DoubleWall][DoubleWallThreeColorRecommendations]")
{
    const std::vector<std::string> colors = {"#FF0000", "#00FF00", "#0000FF"};
    const std::vector<std::string> types(colors.size(), "PLA");
    const auto recommendations = recommend_double_wall_colors(colors, types, 0.2);
    REQUIRE_FALSE(recommendations.empty());
    bool has_pair = false;
    bool has_balanced_triple = false;
    std::set<std::array<int, 3>> triple_weights;
    for (const auto& recipe : recommendations) {
        REQUIRE((recipe.outer_filament >= 1 && recipe.outer_filament <= colors.size()));
        REQUIRE(recipe.inner_components.size() == recipe.inner_ratios.size());
        CHECK(std::accumulate(recipe.inner_ratios.begin(), recipe.inner_ratios.end(), 0) == 100);
        for (unsigned int id : recipe.inner_components) {
            REQUIRE((id >= 1 && id <= colors.size()));
            CHECK(types[id - 1] == types[recipe.outer_filament - 1]);
        }
        has_pair = has_pair || recipe.inner_components.size() == 2;
        if (recipe.inner_components.size() == 3) {
            std::array<int, 3> weights{};
            for (size_t i = 0; i < recipe.inner_components.size(); ++i)
                weights[recipe.inner_components[i] - 1] = recipe.inner_ratios[i];
            triple_weights.insert(weights);
            std::sort(weights.begin(), weights.end());
            has_balanced_triple = has_balanced_triple || weights == std::array<int, 3>{32, 32, 36};
        }
    }
    CHECK(has_pair);
    CHECK(has_balanced_triple);
    CHECK(triple_weights.count(std::array<int, 3>{50, 25, 25}) != 0);
    CHECK(triple_weights.count(std::array<int, 3>{25, 50, 25}) != 0);
    CHECK(triple_weights.count(std::array<int, 3>{25, 25, 50}) != 0);
}

TEST_CASE("three-color wall recommendation previews survive saved helper reload",
          "[MixedFilament][DoubleWall][DoubleWallThreeColorRecommendations]")
{
    const double thickness = GENERATE(0.1, 0.4);
    CAPTURE(thickness);
    const std::vector<std::string> colors = {"#FFFFFF", "#00FFFF", "#FF8080"};
    const auto recommendations = recommend_double_wall_colors(colors, {"PLA", "PLA", "PLA"}, thickness);
    size_t checked_triples = 0;
    for (const auto& recipe : recommendations) {
        if (recipe.inner_components.size() != 3)
            continue;
        ++checked_triples;
        CAPTURE(recipe.outer_filament, recipe.inner_ratios);
        REQUIRE(recipe.inner_ratios.size() == recipe.inner_components.size());

        MixedFilamentManager manager;
        manager.set_outer_wall_thickness(thickness);
        manager.add_custom_filament(recipe.outer_filament, recipe.outer_filament, 0, colors);
        manager.add_custom_filament(recipe.inner_components[0], recipe.inner_components[1], 50, colors);
        manager.mixed_filaments()[0].inner_wall_filaments = {5};
        auto& inner = manager.mixed_filaments()[1];
        inner.internal = true;
        inner.inner_wall_owner_stable_id = manager.mixed_filaments()[0].stable_id;
        inner.distribution_mode = int(MixedFilament::LayerCycle);
        for (size_t i = 0; i < recipe.inner_components.size(); ++i) {
            if (i > 0) {
                inner.gradient_component_ids += "|";
                inner.gradient_component_weights += "/";
            }
            inner.gradient_component_ids += std::to_string(recipe.inner_components[i]);
            inner.gradient_component_weights += std::to_string(recipe.inner_ratios[i]);
        }
        manager.repair_inner_wall_links(colors.size());
        manager.refresh_display_colors(colors);
        CHECK(manager.mixed_filaments()[1].display_color == recipe.inner_color);
        CHECK(manager.mixed_filaments()[0].display_color == recipe.display_color);

        const std::string saved = manager.serialize_custom_entries();
        manager.clear_custom_entries();
        manager.load_custom_entries(saved, colors);
        CHECK_FALSE(manager.repair_inner_wall_links(colors.size()));
        REQUIRE(manager.mixed_filaments().size() == 2);
        CHECK(manager.mixed_filaments()[1].display_color == recipe.inner_color);
        CHECK(manager.mixed_filaments()[0].display_color == recipe.display_color);
        CHECK(manager.resolve_inner_wall_filament(4, colors.size(), 0) == 5);
        CHECK(manager.resolve_infill_filament(4, colors.size()) == 5);
    }
    CHECK(checked_triples > 0);
}

TEST_CASE("limited wall recommendations keep both inner recipe sizes deterministically",
          "[MixedFilament][DoubleWall][DoubleWallThreeColorRecommendations]")
{
    std::vector<std::string> colors = {"#FF0000", "#00FF00", "#0000FF"};
    size_t limit = 2;
    SECTION("two recommendations retain both recipe sizes") {}
    SECTION("many physical colors remain bounded") {
        colors = {"#E53935", "#43A047", "#1E88E5", "#FDD835", "#8E24AA", "#00ACC1",
                  "#FB8C00", "#6D4C41", "#D81B60", "#7CB342", "#3949AB", "#00897B",
                  "#F4511E", "#546E7A", "#FFFFFF", "#101010"};
        limit = 7;
    }
    const std::vector<std::string> types(colors.size(), "PLA");
    const auto recommendations = recommend_double_wall_colors(colors, types, 0.2, limit);
    const auto repeated = recommend_double_wall_colors(colors, types, 0.2, limit);
    CHECK(recommendations.size() <= limit);
    CHECK(std::any_of(recommendations.begin(), recommendations.end(),
        [](const auto& recipe) { return recipe.inner_components.size() == 2; }));
    CHECK(std::any_of(recommendations.begin(), recommendations.end(),
        [](const auto& recipe) { return recipe.inner_components.size() == 3; }));
    REQUIRE(repeated.size() == recommendations.size());
    for (size_t i = 0; i < recommendations.size(); ++i) {
        const auto& recipe = recommendations[i];
        const auto& again = repeated[i];
        CHECK(std::tie(recipe.outer_filament, recipe.inner_components, recipe.inner_ratios,
                       recipe.inner_color, recipe.display_color) ==
              std::tie(again.outer_filament, again.inner_components, again.inner_ratios,
                       again.inner_color, again.display_color));
    }
}

TEST_CASE("double wall recipes reject nested or missing inner selections", "[MixedFilament][InnerWallReferences]")
{
    const std::vector<std::string> colors = {"#ffffff", "#00ffff", "#ff0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors); // Owner F4.
    manager.add_custom_filament(2, 3, 50, colors); // Ordinary inner mixture F5.
    auto &rows = manager.mixed_filaments();
    rows[0].inner_wall_filaments = {5};
    REQUIRE(manager.is_available(4, colors.size()));

    SECTION("a physical inner material remains supported") {
        rows[0].inner_wall_filaments = {2};
        CHECK(manager.is_available(4, colors.size()));
        CHECK(manager.expand_filament_usage({4}, colors.size()).valid());
        return;
    }
    SECTION("a hidden ordinary inner material remains supported") {
        rows[1].internal = true;
        CHECK(manager.is_available(4, colors.size()));
        CHECK(manager.expand_filament_usage({4}, colors.size()).valid());
        return;
    }
    SECTION("another double wall recipe is not a usable inner material") {
        rows[1].inner_wall_filaments = {2};
    }
    SECTION("a self reference is not a usable inner material") {
        rows[0].inner_wall_filaments = {4};
    }
    SECTION("an out of range reference must not silently follow the outer wall") {
        rows[0].inner_wall_filaments = {6};
    }
    SECTION("a disabled inner mixture invalidates its owner") {
        rows[1].enabled = false;
    }

    CHECK_FALSE(manager.is_available(4, colors.size()));
    const ExpandedFilamentUsage usage = manager.expand_filament_usage({4}, colors.size());
    CHECK(usage.invalid_filament_ids == std::vector<unsigned int>{4});
    CHECK(usage.physical_filament_ids.empty());
    CHECK_THROWS(manager.resolve(4, colors.size(), 0));
    CHECK_THROWS(manager.resolve_inner_wall_filament(4, colors.size(), 0));
    CHECK_THROWS(manager.resolve_infill_filament(4, colors.size()));
}

TEST_CASE("physical deletion preserves gradient settings on an incomplete mix", "[MixedFilament]")
{
    for (bool gradient_enabled : {false, true}) {
        std::vector<std::string> colors = {"#ffffff", "#00ffff", "#ff0080"};
        MixedFilamentManager manager;
        manager.add_custom_filament(1, 3, 50, colors);
        auto &row = manager.mixed_filaments().front();
        row.gradient_curve = parse_gradient_curve("0,0.9;1,0.1");
        REQUIRE_FALSE(row.gradient_curve.empty());
        row.gradient_enabled = gradient_enabled;
        row.per_part_gradient = true;
        row.gradient_direction = 1;

        manager.remove_physical_filament(3, colors.size());
        colors.pop_back();
        const std::string staged = manager.serialize_custom_entries();
        MixedFilamentManager loaded;
        loaded.load_custom_entries(staged, colors);
        REQUIRE(loaded.mixed_filaments().size() == 1);
        const auto &missing = loaded.mixed_filaments().front();
        CHECK(missing.has_missing_component());
        CHECK_FALSE(missing.enabled);
        CHECK(missing.occupies_virtual_slot());
        CHECK(loaded.serialize_custom_entries() == staged);
    }
}

TEST_CASE("deleted physical inner selections remain missing across save and renumbering",
          "[MixedFilament][InnerWallReferences]")
{
    std::vector<std::string> colors = {"#ffffff", "#00ffff", "#ff0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);
    manager.add_custom_filament(1, 3, 50, colors);
    manager.mixed_filaments()[0].inner_wall_filaments = {2};
    const uint64_t owner_stable_id = manager.mixed_filaments()[0].stable_id;
    manager.remove_physical_filament(2, colors.size());
    colors.erase(colors.begin() + 1);

    REQUIRE(manager.mixed_filaments()[0].inner_wall_filaments ==
            std::vector<unsigned int>{MixedFilament::MissingInnerWallFilament});
    REQUIRE(manager.mixed_filaments()[0].has_missing_component());
    REQUIRE(manager.mixed_filaments()[0].occupies_virtual_slot());
    REQUIRE_FALSE(manager.mixed_filaments()[0].enabled);
    REQUIRE_FALSE(manager.is_available(3, colors.size()));
    REQUIRE_FALSE(manager.repair_inner_wall_links(colors.size()));

    // Adding a new physical filament at the former ID must not repair the
    // deleted selection by coincidence, nor shift the persisted missing marker.
    colors.push_back("#0000ff");
    manager.remap_inner_wall_filaments({1, 2, 4, 5});
    MixedFilamentManager loaded;
    loaded.load_custom_entries(manager.serialize_custom_entries(), colors);
    REQUIRE(loaded.mixed_filaments().size() == 2);
    CHECK(loaded.mixed_filaments()[0].stable_id == owner_stable_id);
    CHECK(loaded.mixed_filaments()[0].inner_wall_filaments ==
          std::vector<unsigned int>{MixedFilament::MissingInnerWallFilament});
    CHECK_FALSE(loaded.repair_inner_wall_links(colors.size()));
    CHECK_FALSE(loaded.is_available(4, colors.size()));
    CHECK_FALSE(loaded.expand_filament_usage({4}, colors.size()).valid());

    const std::string missing_definition = loaded.serialize_custom_entries();
    loaded.mixed_filaments()[0].inner_wall_filaments = {3};
    loaded.mixed_filaments()[0].enabled = true;
    CHECK_FALSE(MixedFilamentManager::is_definitions_change_append_only(
        missing_definition, loaded.serialize_custom_entries()));
    CHECK(loaded.is_available(4, colors.size()));
    CHECK(loaded.resolve_inner_wall_filament(4, colors.size(), 0) == 3);
}

TEST_CASE("deleting an inner mixture never rebinds its owner to the following slot or another helper",
          "[MixedFilament][InnerWallReferences]")
{
    const std::vector<std::string> colors = {"#ffffff", "#00ffff", "#ff0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors); // Owner F4.
    manager.add_custom_filament(2, 3, 50, colors); // Deleted inner mixture F5.
    manager.add_custom_filament(1, 3, 40, colors); // Surviving public mixture F6.
    manager.add_custom_filament(1, 2, 30, colors); // Unrelated helper F7.
    manager.add_custom_filament(2, 2, 0, colors); // Another owner F8 shares the inner mixture.
    auto &rows = manager.mixed_filaments();
    rows[0].inner_wall_filaments = {5};
    rows[4].inner_wall_filaments = {5};
    rows[3].internal = true;
    SECTION("the referenced mixture is public") {}
    SECTION("the referenced mixture is an owned hidden helper") {
        rows[1].internal = true;
        rows[1].inner_wall_owner_stable_id = rows[0].stable_id;
    }
    const uint64_t survivor_id = rows[2].stable_id;
    rows[1].deleted = true;
    rows[1].enabled = false;
    manager.remap_inner_wall_filaments({1, 2, 3, 4, 0, 5, 6, 7});

    CHECK(rows[0].inner_wall_filaments ==
          std::vector<unsigned int>{MixedFilament::MissingInnerWallFilament});
    REQUIRE(manager.mixed_filament_from_id(5, colors.size()) != nullptr);
    CHECK(manager.mixed_filament_from_id(5, colors.size())->stable_id == survivor_id);
    manager.repair_inner_wall_links(colors.size());
    CHECK(rows[1].deleted);
    CHECK_FALSE(rows[1].enabled);
    CHECK(rows[3].inner_wall_owner_stable_id == 0);
    CHECK_FALSE(manager.repair_inner_wall_links(colors.size()));

    MixedFilamentManager loaded;
    loaded.load_custom_entries(manager.serialize_custom_entries(), colors);
    CHECK_FALSE(loaded.repair_inner_wall_links(colors.size()));
    for (const auto* current : {&manager, &loaded}) {
        for (unsigned int owner_id : {4u, 7u}) {
            CAPTURE(owner_id);
            const auto* owner = current->mixed_filament_from_id(owner_id, colors.size());
            REQUIRE(owner != nullptr);
            CHECK(owner->inner_wall_filaments ==
                  std::vector<unsigned int>{MixedFilament::MissingInnerWallFilament});
            CHECK_FALSE(current->is_available(owner_id, colors.size()));
            CHECK_FALSE(current->expand_filament_usage({owner_id}, colors.size()).valid());
            CHECK_THROWS(current->resolve_inner_wall_filament(owner_id, colors.size(), 0));
            CHECK_THROWS(current->resolve_infill_filament(owner_id, colors.size()));
        }
    }
    CHECK(loaded.mixed_filaments()[1].deleted);
    CHECK(loaded.mixed_filaments()[3].inner_wall_owner_stable_id == 0);
}

TEST_CASE("deleting an inner mixture physical component invalidates the double wall owner",
          "[MixedFilament][InnerWallReferences]")
{
    std::vector<std::string> colors = {"#ffffff", "#00ffff", "#ff0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors); // Owner F4.
    manager.add_custom_filament(2, 3, 50, colors); // Inner mixture F5.
    manager.mixed_filaments()[0].inner_wall_filaments = {5};
    SECTION("a public inner mixture") {}
    SECTION("an owned hidden inner mixture") {
        manager.mixed_filaments()[1].internal = true;
        manager.mixed_filaments()[1].inner_wall_owner_stable_id = manager.mixed_filaments()[0].stable_id;
    }
    manager.remove_physical_filament(2, colors.size());
    colors.erase(colors.begin() + 1);

    CHECK(manager.mixed_filaments()[0].inner_wall_filaments == std::vector<unsigned int>{4});
    CHECK(manager.mixed_filaments()[1].has_missing_component());
    CHECK_FALSE(manager.is_available(3, colors.size()));
    CHECK_FALSE(manager.expand_filament_usage({3}, colors.size()).valid());
    CHECK_FALSE(manager.repair_inner_wall_links(colors.size()));

    MixedFilamentManager loaded;
    loaded.load_custom_entries(manager.serialize_custom_entries(), colors);
    REQUIRE(loaded.mixed_filaments().size() == 2);
    CHECK_FALSE(loaded.repair_inner_wall_links(colors.size()));
    CHECK_FALSE(loaded.is_available(3, colors.size()));
    CHECK(loaded.mixed_filaments()[0].inner_wall_filaments == std::vector<unsigned int>{4});
    CHECK_THROWS(loaded.resolve(3, colors.size(), 0));

    loaded.mixed_filaments()[1].component_a = 1;
    loaded.mixed_filaments()[1].enabled = true;
    CHECK(loaded.is_available(3, colors.size()));
    CHECK(loaded.resolve_inner_wall_filament(3, colors.size(), 0) == 4);
}

TEST_CASE("surviving ordinary inner mixtures follow their remapped slot",
          "[MixedFilament][InnerWallReferences]")
{
    const std::vector<std::string> colors = {"#ffffff", "#00ffff", "#ff0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 2, 30, colors); // Unrelated deleted F4.
    manager.add_custom_filament(1, 1, 0, colors); // Owner F5.
    manager.add_custom_filament(2, 3, 50, colors); // Inner mixture F6.
    auto &rows = manager.mixed_filaments();
    rows[1].inner_wall_filaments = {6};
    const uint64_t inner_stable_id = rows[2].stable_id;
    rows[0].deleted = true;
    rows[0].enabled = false;
    manager.remap_inner_wall_filaments({1, 2, 3, 0, 4, 5});
    REQUIRE_FALSE(manager.repair_inner_wall_links(colors.size()));
    CHECK(rows[1].inner_wall_filaments == std::vector<unsigned int>{5});
    CHECK(manager.is_available(4, colors.size()));
    REQUIRE(manager.mixed_filament_from_id(5, colors.size()) != nullptr);
    CHECK(manager.mixed_filament_from_id(5, colors.size())->stable_id == inner_stable_id);
}

TEST_CASE("unknown dangling inner references never adopt an unrelated hidden mixture",
          "[MixedFilament][InnerWallReferences]")
{
    const std::vector<std::string> colors = {"#ffffff", "#00ffff", "#ff0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);
    manager.add_custom_filament(2, 3, 50, colors);
    auto &rows = manager.mixed_filaments();
    rows[0].inner_wall_filaments = {20};
    rows[1].internal = true;
    REQUIRE(manager.repair_inner_wall_links(colors.size()));
    CHECK(rows[0].inner_wall_filaments ==
          std::vector<unsigned int>{MixedFilament::MissingInnerWallFilament});
    CHECK(rows[1].inner_wall_owner_stable_id == 0);
    CHECK_FALSE(manager.is_available(4, colors.size()));
    CHECK_FALSE(manager.repair_inner_wall_links(colors.size()));
}

TEST_CASE("physical filament additions preserve double wall inner recipe identity",
          "[MixedFilament][InnerWallReferences][InnerWallBundleRemap]")
{
    const bool hidden = GENERATE(false, true);
    const bool owner_first = GENERATE(false, true);
    const unsigned int added = GENERATE(1u, 3u);
    CAPTURE(hidden, owner_first, added);
    PresetBundle bundle;
    REQUIRE(bundle.set_num_filaments(4, "#ffffff"));
    const auto colors = bundle.project_config.option<ConfigOptionStrings>("filament_colour")->values;
    auto &manager = bundle.mixed_filaments;
    if (owner_first) {
        manager.add_custom_filament(1, 1, 0, colors);
        manager.add_custom_filament(2, 3, 50, colors);
    } else {
        manager.add_custom_filament(2, 3, 50, colors);
        manager.add_custom_filament(1, 1, 0, colors);
    }
    const size_t owner_index = owner_first ? 0 : 1;
    const size_t inner_index = owner_first ? 1 : 0;
    auto &rows = manager.mixed_filaments();
    rows[owner_index].inner_wall_filaments = {unsigned(5 + inner_index)};
    rows[inner_index].internal = hidden;
    rows[inner_index].inner_wall_owner_stable_id = hidden ? rows[owner_index].stable_id : 0;
    const uint64_t inner_stable_id = rows[inner_index].stable_id;
    const std::string definitions = manager.serialize_custom_entries();
    bundle.project_config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));
    bundle.prints.get_edited_preset().config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));

    REQUIRE(bundle.set_num_filaments(4 + added, "#0000ff"));
    const unsigned int owner_id = unsigned(5 + added + owner_index);
    const unsigned int inner_id = unsigned(5 + added + inner_index);
    CHECK(manager.is_available(owner_id, 4 + added));
    CHECK(manager.resolve_inner_wall_filament(owner_id, 4 + added, 0) == inner_id);
    REQUIRE(manager.mixed_filament_from_id(inner_id, 4 + added) != nullptr);
    CHECK(manager.mixed_filament_from_id(inner_id, 4 + added)->stable_id == inner_stable_id);
    CHECK_FALSE(manager.repair_inner_wall_links(4 + added));
    const std::string remapped_definitions = manager.serialize_custom_entries();
    CHECK(bundle.project_config.opt_string("mixed_filament_definitions") == remapped_definitions);
    CHECK(bundle.prints.get_edited_preset().config.opt_string("mixed_filament_definitions") == remapped_definitions);

    // Initialization receives no old count and must preserve current-layout IDs.
    bundle.update_multi_material_filament_presets();
    CHECK(bundle.consume_last_filament_id_remap().empty());
    CHECK(manager.resolve_inner_wall_filament(owner_id, 4 + added, 0) == inner_id);
    CHECK(manager.serialize_custom_entries() == remapped_definitions);
}

TEST_CASE("physical filament deletion remaps inner recipes once and preserves invalid dependencies",
          "[MixedFilament][InnerWallReferences][InnerWallBundleRemap]")
{
    const bool hidden = GENERATE(false, true);
    const bool remove_inner_component = GENERATE(false, true);
    CAPTURE(hidden, remove_inner_component);
    PresetBundle bundle;
    REQUIRE(bundle.set_num_filaments(4, "#ffffff"));
    const auto colors = bundle.project_config.option<ConfigOptionStrings>("filament_colour")->values;
    auto &manager = bundle.mixed_filaments;
    manager.add_custom_filament(2, 3, 50, colors); // Inner F5.
    manager.add_custom_filament(1, 1, 0, colors); // Owner F6.
    auto &rows = manager.mixed_filaments();
    rows[0].internal = hidden;
    rows[0].inner_wall_owner_stable_id = hidden ? rows[1].stable_id : 0;
    rows[1].inner_wall_filaments = {5};
    const uint64_t inner_stable_id = rows[0].stable_id;
    const std::string definitions = manager.serialize_custom_entries();
    bundle.project_config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));
    bundle.prints.get_edited_preset().config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));

    REQUIRE(bundle.update_num_filaments(remove_inner_component ? 1 : 3));
    REQUIRE(manager.mixed_filaments().size() == 2);
    CHECK(manager.mixed_filaments()[1].inner_wall_filaments == std::vector<unsigned int>{4});
    REQUIRE(manager.mixed_filament_from_id(4, 3) != nullptr);
    CHECK(manager.mixed_filament_from_id(4, 3)->stable_id == inner_stable_id);
    CHECK(manager.is_available(5, 3) == !remove_inner_component);
    CHECK_FALSE(manager.repair_inner_wall_links(3));
    const std::string remapped_definitions = manager.serialize_custom_entries();
    CHECK(bundle.project_config.opt_string("mixed_filament_definitions") == remapped_definitions);
    CHECK(bundle.prints.get_edited_preset().config.opt_string("mixed_filament_definitions") == remapped_definitions);
    MixedFilamentManager loaded;
    loaded.load_custom_entries(remapped_definitions,
        bundle.project_config.option<ConfigOptionStrings>("filament_colour")->values);
    CHECK(loaded.is_available(5, 3) == !remove_inner_component);
    CHECK(loaded.mixed_filaments()[1].inner_wall_filaments == std::vector<unsigned int>{4});
}

TEST_CASE("physical inner deletion and explicit merge keep distinct outcomes through bundle reload",
          "[MixedFilament][InnerWallReferences][InnerWallBundleRemap]")
{
    const bool merge = GENERATE(false, true);
    CAPTURE(merge);
    PresetBundle bundle;
    REQUIRE(bundle.set_num_filaments(3, "#ffffff"));
    const auto colors = bundle.project_config.option<ConfigOptionStrings>("filament_colour")->values;
    auto &manager = bundle.mixed_filaments;
    manager.add_custom_filament(1, 1, 0, colors); // Owner F4.
    manager.mixed_filaments()[0].inner_wall_filaments = {2};
    const std::string definitions = manager.serialize_custom_entries();
    bundle.project_config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));
    bundle.prints.get_edited_preset().config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));

    // Merge physical F2 into F3, or delete it without a replacement.
    REQUIRE(bundle.update_num_filaments(1, merge ? 2 : -1));
    const unsigned int expected_inner = merge ? 2 : MixedFilament::MissingInnerWallFilament;
    REQUIRE(manager.mixed_filaments().size() == 1);
    CHECK(manager.mixed_filaments()[0].inner_wall_filaments == std::vector<unsigned int>{expected_inner});
    CHECK(manager.mixed_filaments()[0].occupies_virtual_slot());
    CHECK(manager.is_available(3, 2) == merge);
    CHECK_FALSE(manager.repair_inner_wall_links(2));

    REQUIRE(bundle.set_num_filaments(3, "#00ffff"));
    CHECK(manager.mixed_filaments()[0].inner_wall_filaments == std::vector<unsigned int>{expected_inner});
    CHECK(manager.is_available(4, 3) == merge);
    const std::string remapped_definitions = manager.serialize_custom_entries();
    CHECK(bundle.project_config.opt_string("mixed_filament_definitions") == remapped_definitions);
    CHECK(bundle.prints.get_edited_preset().config.opt_string("mixed_filament_definitions") == remapped_definitions);
    bundle.update_multi_material_filament_presets();
    CHECK(bundle.consume_last_filament_id_remap().empty());
    CHECK(manager.mixed_filaments()[0].inner_wall_filaments == std::vector<unsigned int>{expected_inner});
    CHECK(manager.is_available(4, 3) == merge);
}


TEST_CASE("physical count transactions remap double wall helpers once across batch changes",
          "[MixedFilament][InnerWallReferences][InnerWallBundleRemap]")
{
    const bool hidden = GENERATE(false, true);
    const bool owner_first = GENERATE(false, true);
    CAPTURE(hidden, owner_first);
    PresetBundle bundle;
    REQUIRE(bundle.set_num_filaments(4, "#ffffff"));
    auto &manager = bundle.mixed_filaments;
    const auto colors = bundle.project_config.option<ConfigOptionStrings>("filament_colour")->values;
    if (owner_first) {
        manager.add_custom_filament(1, 1, 0, colors);
        manager.add_custom_filament(2, 3, 50, colors);
    } else {
        manager.add_custom_filament(2, 3, 50, colors);
        manager.add_custom_filament(1, 1, 0, colors);
    }
    const size_t owner_index = owner_first ? 0 : 1;
    const size_t helper_index = owner_first ? 1 : 0;
    manager.mixed_filaments()[owner_index].inner_wall_filaments = {unsigned(5 + helper_index)};
    manager.mixed_filaments()[helper_index].internal = hidden;
    manager.mixed_filaments()[helper_index].inner_wall_owner_stable_id =
        hidden ? manager.mixed_filaments()[owner_index].stable_id : 0;
    const uint64_t owner_stable_id = manager.mixed_filaments()[owner_index].stable_id;
    const uint64_t helper_stable_id = manager.mixed_filaments()[helper_index].stable_id;
    const std::string definitions = manager.serialize_custom_entries();
    bundle.project_config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));
    bundle.prints.get_edited_preset().config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));

    unsigned int old_count = 4;
    const auto change_count = [&](unsigned int count) {
        REQUIRE(bundle.set_num_filaments(count, "#00ffff"));
        REQUIRE(bundle.filament_presets.size() == count);
        REQUIRE(manager.virtual_count() == 2);
        const unsigned int owner_id = unsigned(count + 1 + owner_index);
        const unsigned int helper_id = unsigned(count + 1 + helper_index);
        const MixedFilament *owner = manager.mixed_filament_from_id(owner_id, count);
        const MixedFilament *helper = manager.mixed_filament_from_id(helper_id, count);
        REQUIRE(owner != nullptr);
        REQUIRE(helper != nullptr);
        CHECK(owner->stable_id == owner_stable_id);
        CHECK(helper->stable_id == helper_stable_id);
        CHECK(helper->internal == hidden);
        CHECK(owner->inner_wall_filaments == std::vector<unsigned int>{helper_id});
        CHECK(manager.resolve_inner_wall_filament(owner_id, count, 2) == helper_id);
        CHECK(manager.is_available(owner_id, count));
        CHECK(manager.potential_physical_filaments(owner_id, count) ==
              std::vector<unsigned int>{1, 2, 3});

        std::vector<unsigned int> expected_remap;
        for (unsigned int id = 1; id <= old_count; ++id)
            expected_remap.push_back(id <= count ? id : 0);
        expected_remap.push_back(count + 1);
        expected_remap.push_back(count + 2);
        CHECK(bundle.consume_last_filament_id_remap() == expected_remap);
        old_count = count;

        const std::string committed = manager.serialize_custom_entries();
        CHECK(bundle.project_config.opt_string("mixed_filament_definitions") == committed);
        CHECK(bundle.prints.get_edited_preset().config.opt_string("mixed_filament_definitions") == committed);
        MixedFilamentManager loaded;
        loaded.load_custom_entries(committed,
            bundle.project_config.option<ConfigOptionStrings>("filament_colour")->values);
        REQUIRE(loaded.virtual_count() == 2);
        CHECK(loaded.resolve_inner_wall_filament(owner_id, count, 2) == helper_id);
        CHECK(loaded.is_available(owner_id, count));
        CHECK(loaded.mixed_filament_from_id(helper_id, count)->stable_id == helper_stable_id);
    };

    SECTION("growing then shrinking several physical slots preserves the helper") {
        change_count(7);
        change_count(3);
    }
    SECTION("shrinking then growing uses the committed namespace as the next source") {
        change_count(3);
        change_count(6);
    }
}

TEST_CASE("surface warnings follow listed double wall recipes even before assignment", "[MixedFilament][DoubleWallSurfaceWarning]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    MixedFilamentManager manager;
    CHECK_FALSE(GUI::has_listed_double_wall_filament(manager));
    manager.add_custom_filament(2, 3, 50, colors); // Ordinary mixture F4.
    CHECK_FALSE(GUI::has_listed_double_wall_filament(manager));
    manager.add_custom_filament(1, 1, 0, colors);  // Public dual-wall owner F5.
    auto& rows = manager.mixed_filaments();
    rows[1].inner_wall_filaments = {4};
    bool expected = true;

    SECTION("an unused public recipe warns without model or painting data") {}
    SECTION("a physical inner wall also warns") {
        rows[1].inner_wall_filaments = {2};
    }
    SECTION("a visible owner with a missing physical component still warns") {
        rows[1].component_a = 0;
        rows[1].enabled = false;
        REQUIRE(rows[1].occupies_virtual_slot());
        REQUIRE_FALSE(rows[1].is_available(colors.size()));
    }
    SECTION("a visible owner with a deleted inner material still warns") {
        rows[1].inner_wall_filaments = {MixedFilament::MissingInnerWallFilament};
        rows[1].enabled = false;
        REQUIRE(rows[1].occupies_virtual_slot());
        REQUIRE_FALSE(rows[1].is_available(colors.size()));
    }
    SECTION("private helpers do not warn") {
        rows[1].internal = true;
        expected = false;
    }
    SECTION("deleted tombstones do not warn") {
        rows[1].deleted = true;
        rows[1].enabled = false;
        expected = false;
    }
    SECTION("disabled complete recipes still listed in the sidebar warn") {
        rows[1].enabled = false;
        REQUIRE_FALSE(rows[1].occupies_virtual_slot());
    }
    SECTION("an ordinary mixture with default inner assignments does not warn") {
        rows[1].inner_wall_filaments = {0};
        expected = false;
    }
    CHECK(GUI::has_listed_double_wall_filament(manager) == expected);
}

TEST_CASE("body filament inventory includes the wall role when walls are enabled",
          "[MixedFilament][WallFilament][InnerWallRuntimeInventory]")
{
    const int wall_loops = GENERATE(0, 1, 2, 4);
    const int wall_filament = GENERATE(0, 5);
    const int scope = GENERATE(0, 1, 2, 3);
    CAPTURE(wall_loops, wall_filament, scope);

    DynamicPrintConfig config;
    config.set_key_value("wall_loops", new ConfigOptionInt(1));
    config.set_key_value("wall_filament", new ConfigOptionInt(1));
    Model model;
    ModelObject *object = model.add_object();
    const auto set_roles = [&](auto &target) {
        target.set_key_value("wall_loops", new ConfigOptionInt(wall_loops));
        target.set_key_value("wall_filament", new ConfigOptionInt(wall_filament));
    };
    if (scope == 0)
        set_roles(config);
    else if (scope == 1)
        set_roles(object->config);
    else if (scope == 2) {
        indexed_triangle_set mesh;
        mesh.vertices = {Vec3f(0, 0, 0), Vec3f(10, 0, 0), Vec3f(0, 10, 0)};
        mesh.indices.emplace_back(0, 1, 2);
        set_roles(object->add_volume(TriangleMesh(mesh))->config);
    } else
        set_roles(object->layer_config_ranges[{0., 5.}]);

    TextureMappingManager texture;
    texture.reset({3, 2});
    const auto runtime_ids = collect_object_body_runtime_filaments(*object, config, texture);
    CHECK(std::count(runtime_ids.begin(), runtime_ids.end(), 5u) ==
          (wall_loops > 0 && wall_filament > 0 ? 1 : 0));
    CHECK(std::find(runtime_ids.begin(), runtime_ids.end(), 0u) == runtime_ids.end());
}

TEST_CASE("potential physical inventory expands hidden inner helpers with bounded references",
          "[MixedFilament][InnerWallRuntimeInventory]")
{
    const std::vector<std::string> colors{"#ffffff", "#00ffff", "#ff0080"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors); // Public owner F4.
    manager.add_custom_filament(2, 3, 50, colors); // Hidden helper F5.
    auto &rows = manager.mixed_filaments();
    rows[0].inner_wall_filaments = {5};
    rows[1].internal = true;
    rows[1].inner_wall_owner_stable_id = rows[0].stable_id;
    std::vector<unsigned int> expected{1, 2, 3};

    SECTION("the shared runtime resolver includes every hidden physical component") {
        TextureMappingManager texture;
        texture.reset(texture_mapping_id_context(colors.size(), manager));
        const auto resolved = resolve_runtime_filament_candidates({4}, colors.size(), manager, texture);
        CHECK(resolved.complete());
        CHECK(resolved.physical_ids_1based == expected);
        CHECK(manager.potential_physical_filaments(5, colors.size()) ==
              std::vector<unsigned int>{2, 3});
    }
    SECTION("unknown zero and duplicate inner IDs cannot become physical tools") {
        rows[0].inner_wall_filaments = {0, 99, 5, 5};
        CHECK_FALSE(manager.is_available(4, colors.size()));
        CHECK(manager.potential_physical_filaments(0, colors.size()).empty());
        CHECK(manager.potential_physical_filaments(99, colors.size()).empty());
    }
    SECTION("a self cycle does not repeat the owner or hide a valid helper") {
        rows[0].inner_wall_filaments = {4, 5};
        CHECK_FALSE(manager.is_available(4, colors.size()));
    }
    SECTION("a two row cycle terminates while preserving reachable physical IDs") {
        rows[1].inner_wall_filaments = {4};
        CHECK_FALSE(manager.is_available(4, colors.size()));
    }
    SECTION("an unavailable helper contributes no physical components") {
        rows[1].enabled = false;
        expected = {1};
    }
    SECTION("an explicitly missing inner selection keeps the owner unavailable") {
        rows[0].inner_wall_filaments = {MixedFilament::MissingInnerWallFilament};
        expected.clear();
    }

    const std::string definitions = manager.serialize_custom_entries();
    CHECK(manager.potential_physical_filaments(4, colors.size()) == expected);
    CHECK(manager.serialize_custom_entries() == definitions);
}

namespace {

struct ScopedMixedDisplayResources {
    const std::string previous_resources = resources_dir();
    const std::string previous_data = data_dir();
    const boost::filesystem::path bundled =
        boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    const boost::filesystem::path isolated_data = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("mixed-display-%%%%-%%%%-%%%%");

    ScopedMixedDisplayResources()
    {
        set_resources_dir(bundled.string());
        set_data_dir(isolated_data.string(), true);
        BaseColorSpectra::invalidate();
    }
    ~ScopedMixedDisplayResources()
    {
        set_resources_dir(previous_resources);
        set_data_dir(previous_data, true);
        BaseColorSpectra::invalidate();
        boost::system::error_code error;
        boost::filesystem::remove_all(isolated_data, error);
    }
};

} // namespace

TEST_CASE("one click display predictions refresh while catalog metadata survives reload beside private inner wall recipes",
          "[MixedFilament][DoubleWall][DisplayColorOverride]")
{
    ScopedMixedDisplayResources resources;
    const std::vector<std::string> colors = {"#007AC1", "#FFFFFF", "#000000"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);  // Public owner F4.
    manager.add_custom_filament(2, 3, 50, colors); // Private inner mixture F5.
    manager.add_custom_filament(1, 2, 35, colors); // One-click mixture F6.
    auto& rows = manager.mixed_filaments();
    rows[0].inner_wall_filaments = {5};
    rows[1].internal = true;
    rows[1].inner_wall_owner_stable_id = rows[0].stable_id;
    rows[2].display_color_override = "#123456";
    const auto owner_stable_id = rows[0].stable_id;
    const auto helper_stable_id = rows[1].stable_id;
    const auto ordinary_stable_id = rows[2].stable_id;
    manager.refresh_display_colors(colors);
    REQUIRE(rows[2].display_color == BaseColorSpectra::predict_color_multi({colors[0], colors[1]}, {65, 35}));
    REQUIRE(rows[2].display_color != "#123456");
    const auto expected_colors = manager.display_colors();
    const std::string definitions = manager.serialize_custom_entries();

    MixedFilamentManager loaded;
    loaded.load_custom_entries(definitions, colors);
    REQUIRE(loaded.mixed_filaments().size() == 3);
    const auto& restored = loaded.mixed_filaments();
    CHECK(restored[0].stable_id == owner_stable_id);
    CHECK(restored[1].stable_id == helper_stable_id);
    CHECK(restored[2].stable_id == ordinary_stable_id);
    CHECK(restored[0].inner_wall_filaments == std::vector<unsigned int>{5});
    CHECK(restored[1].internal);
    CHECK(restored[1].inner_wall_owner_stable_id == owner_stable_id);
    CHECK(restored[2].display_color_override == "#123456");
    CHECK(restored[2].manual_pattern.empty());
    CHECK(loaded.display_colors() == expected_colors);
    CHECK(loaded.serialize_custom_entries() == definitions);
    CHECK(loaded.resolve_inner_wall_filament(4, colors.size(), 0) == 5);
    CHECK(GUI::user_visible_filament_ids(colors.size(), loaded) ==
          std::vector<unsigned int>{1, 2, 3, 4, 6});
}

TEST_CASE("catalog display overrides cannot freeze private or double wall previews",
          "[MixedFilament][DoubleWall][DisplayColorOverride]")
{
    const std::vector<std::string> colors = {"#007AC1", "#FFFFFF", "#000000"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);  // Public owner F4.
    manager.add_custom_filament(2, 3, 50, colors); // Private inner mixture F5.
    auto& rows = manager.mixed_filaments();
    rows[0].inner_wall_filaments = {5};
    rows[1].internal = true;
    rows[1].inner_wall_owner_stable_id = rows[0].stable_id;
    manager.set_outer_wall_thickness(0.1);
    manager.refresh_display_colors(colors);
    const auto expected_colors = manager.display_colors();

    // Stale catalog colors may arrive through a saved project or a copied row.
    rows[0].display_color_override = "#123456";
    rows[1].display_color_override = "#654321";
    MixedFilamentManager loaded;
    loaded.set_outer_wall_thickness(0.1);
    loaded.load_custom_entries(manager.serialize_custom_entries(), colors);
    REQUIRE(loaded.mixed_filaments().size() == 2);
    REQUIRE(loaded.display_colors() == expected_colors);
    auto& restored = loaded.mixed_filaments();
    REQUIRE(restored[0].display_color_override == "#123456");
    REQUIRE(restored[1].display_color_override == "#654321");
    CHECK(restored[1].internal);
    CHECK(restored[1].inner_wall_owner_stable_id == restored[0].stable_id);

    SECTION("changing wall thickness still updates the composed preview") {
        loaded.set_outer_wall_thickness(0.6);
        loaded.refresh_display_colors(colors);
        CHECK(restored[0].display_color != expected_colors[0]);
        CHECK(restored[1].display_color == expected_colors[1]);
    }
    SECTION("changing the private recipe still updates both dependent previews") {
        restored[1].mix_b_percent = 85;
        loaded.refresh_display_colors(colors);
        CHECK(restored[1].display_color != expected_colors[1]);
        CHECK(restored[0].display_color != expected_colors[0]);
    }
    CHECK(loaded.resolve_inner_wall_filament(4, colors.size(), 0) == 5);
}

TEST_CASE("saved ordinary recipes replace stale catalog overrides with measured predictions",
          "[MixedFilament][DisplayColorOverride][MeasuredColorRecipes]")
{
    ScopedMixedDisplayResources resources;
    const std::vector<std::string> colors = {"#0086D6", "#EC008C"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 2, 85, colors);
    auto& recipe = manager.mixed_filaments().front();
    recipe.display_color_override = "#123456";
    SECTION("ordinary two-color ratio") {}
    SECTION("manual layer sequence") { recipe.manual_pattern = std::string(3, '1') + std::string(17, '2'); }
    manager.refresh_display_colors(colors);
    REQUIRE(recipe.display_color == "#95518C");
    CHECK(recipe.display_color_override == "#123456");
    const std::string serialized = manager.serialize_custom_entries();
    MixedFilamentManager loaded;
    loaded.load_custom_entries(serialized, colors);
    REQUIRE(loaded.mixed_filaments().size() == 1);
    CHECK(loaded.mixed_filaments().front().display_color == "#95518C");
    CHECK(loaded.mixed_filaments().front().display_color_override == "#123456");
    CHECK(loaded.serialize_custom_entries() == serialized);
}

TEST_CASE("incomplete saved recipes retain catalog color until physical references are repaired",
          "[MixedFilament][DisplayColorOverride][MeasuredColorRecipes]")
{
    ScopedMixedDisplayResources resources;
    const std::vector<std::string> colors = {"#0086D6", "#EC008C"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 2, 85, colors);
    auto& recipe = manager.mixed_filaments().front();
    recipe.component_a = 0;
    recipe.component_b = 0;
    recipe.enabled = false;
    recipe.display_color_override = "#123456";
    SECTION("ordinary missing references") {}
    SECTION("manual sequence without a usable component") { recipe.manual_pattern = "1122"; }
    manager.refresh_display_colors(colors);
    CHECK(recipe.display_color == "#123456");
    const std::string serialized = manager.serialize_custom_entries();
    MixedFilamentManager loaded;
    loaded.load_custom_entries(serialized, colors);
    REQUIRE(loaded.mixed_filaments().size() == 1);
    auto& restored = loaded.mixed_filaments().front();
    CHECK(restored.display_color == "#123456");
    CHECK(restored.display_color_override == "#123456");
    CHECK_FALSE(restored.enabled);
    CHECK(loaded.serialize_custom_entries() == serialized);
    restored.component_a = 1;
    restored.component_b = 2;
    restored.manual_pattern.clear();
    restored.mix_b_percent = 85;
    restored.enabled = true;
    loaded.refresh_display_colors(colors);
    CHECK(restored.display_color == "#95518C");
    CHECK(restored.display_color_override == "#123456");
}


TEST_CASE("shared white display colors retain the physical product family in mixed predictions",
          "[MixedFilament][MeasuredColorRecipes][PhysicalMaterialIdentity]")
{
    ScopedMixedDisplayResources resources;
    const std::vector<std::string> colors = {"#0086D6", "#FFFFFF"};
    const std::string opaque_white = BaseColorSpectra::spectral_color_hex("#FFFFFF", "Hyper PLA");
    const std::string translucent_white = BaseColorSpectra::spectral_color_hex("#FFFFFF", "Hyper PLA-Translucent");
    REQUIRE(opaque_white != translucent_white);
    const std::string cyan = BaseColorSpectra::spectral_color_hex(colors[0], "Hyper PLA-Translucent");
    const std::string opaque_mix = BaseColorSpectra::predict_color_multi({cyan, opaque_white}, {50, 50});
    const std::string translucent_mix = BaseColorSpectra::predict_color_multi({cyan, translucent_white}, {50, 50});
    REQUIRE(opaque_mix != translucent_mix);

    MixedFilamentManager manager;
    manager.set_physical_filament_materials({"Hyper PLA-Translucent", "Hyper PLA"});
    manager.add_custom_filament(1, 2, 50, colors);
    SECTION("ordinary ratios") {}
    SECTION("manual layer patterns") { manager.mixed_filaments()[0].manual_pattern = "12"; }
    manager.refresh_display_colors(colors);
    CHECK(manager.mixed_filaments()[0].display_color == opaque_mix);
    const std::string serialized = manager.serialize_custom_entries();

    manager.set_physical_filament_materials({"Hyper PLA-Translucent", "Hyper PLA-Translucent"});
    manager.refresh_display_colors(colors);
    CHECK(manager.mixed_filaments()[0].display_color == translucent_mix);
    CHECK(manager.serialize_custom_entries() == serialized);

    manager.mixed_filaments()[0].manual_pattern.clear();
    manager.mixed_filaments()[0].mix_b_percent = 100;
    manager.refresh_display_colors(colors);
    CHECK(manager.mixed_filaments()[0].display_color == "#FFFFFF");
    manager.mixed_filaments()[0].mix_b_percent = 0;
    manager.refresh_display_colors(colors);
    CHECK(manager.mixed_filaments()[0].display_color == "#0086D6");
}

TEST_CASE("physical product context follows removed slots and is cleared when definitions are loaded",
          "[MixedFilament][MeasuredColorRecipes][PhysicalMaterialIdentity]")
{
    ScopedMixedDisplayResources resources;
    const std::vector<std::string> colors = {"#000000", "#0086D6", "#FFFFFF"};
    const std::vector<std::string> remaining = {colors[1], colors[2]};
    const std::string expected = BaseColorSpectra::predict_color_multi({"#007DB0", "#E7E7DE"}, {50, 50});
    MixedFilamentManager manager;
    manager.set_physical_filament_materials({"Hyper PLA", "Hyper PLA-Translucent", "Hyper PLA"});
    manager.add_custom_filament(2, 3, 50, colors);
    manager.remove_physical_filament(1, 3);
    manager.refresh_display_colors(remaining);
    REQUIRE(manager.mixed_filaments()[0].display_color == expected);
    const std::string serialized = manager.serialize_custom_entries();

    manager.clear_custom_entries();
    manager.load_custom_entries(serialized, remaining);
    // A project load has no serialized family context. Its owner must rebuild
    // that context; the previous project's slots must not silently survive.
    CHECK(manager.mixed_filaments()[0].display_color ==
          BaseColorSpectra::predict_color_multi(remaining, {50, 50}));
    manager.set_physical_filament_materials({"Hyper PLA-Translucent", "Hyper PLA"});
    manager.refresh_display_colors(remaining);
    CHECK(manager.mixed_filaments()[0].display_color == expected);
    CHECK(manager.serialize_custom_entries() == serialized);
}

TEST_CASE("double wall previews resolve physical white using its own product family",
          "[MixedFilament][DoubleWall][PhysicalMaterialIdentity]")
{
    ScopedMixedDisplayResources resources;
    const std::vector<std::string> colors = {"#0086D6", "#FFFFFF"};
    MixedFilamentManager manager;
    manager.set_physical_filament_materials({"Hyper PLA-Translucent", "Hyper PLA"});
    manager.add_custom_filament(1, 1, 0, colors);
    manager.mixed_filaments()[0].inner_wall_filaments = {2};
    SECTION("physical inner wall") {}
    SECTION("pure private inner-wall helper") {
        manager.add_custom_filament(2, 2, 0, colors);
        manager.mixed_filaments()[1].internal = true;
        manager.mixed_filaments()[0].inner_wall_filaments = {4};
    }
    manager.refresh_display_colors(colors);
    const auto composite = [&manager](const std::string &white) {
        return double_wall_composite_hex("#007DB0", white,
            double_wall_display_transmittance("#007DB0", manager.outer_wall_thickness()));
    };
    CHECK(manager.mixed_filaments()[0].display_color == composite("#E7E7DE"));
    manager.set_physical_filament_materials({"Hyper PLA-Translucent", "Hyper PLA-Translucent"});
    manager.refresh_display_colors(colors);
    CHECK(manager.mixed_filaments()[0].display_color == composite("#CACEC9"));
}

TEST_CASE("preset bundle refreshes product context after reload and same RGB preset changes",
          "[MixedFilament][MeasuredColorRecipes][PhysicalMaterialIdentity]")
{
    ScopedMixedDisplayResources resources;
    PresetBundle bundle;
    REQUIRE(bundle.set_num_filaments(2, "#FFFFFF"));
    DynamicPrintConfig filament_config = bundle.filaments.get_selected_preset().config;
    filament_config.set_key_value("filament_type", new ConfigOptionStrings({"PLA"}));
    const std::string opaque_name = "Hyper PLA @ Identity Test";
    const std::string translucent_name = "Hyper PLA-Translucent @ Identity Test";
    bundle.filaments.load_preset("", opaque_name, filament_config, false);
    bundle.filaments.load_preset("", translucent_name, filament_config, false);
    bundle.filament_presets = {translucent_name, opaque_name};
    auto &colors = bundle.project_config.option<ConfigOptionStrings>("filament_colour")->values;
    colors = {"#0086D6", "#FFFFFF"};
    bundle.update_multi_material_filament_presets();
    auto &manager = bundle.mixed_filaments;
    manager.add_custom_filament(1, 2, 50, colors);
    const std::string expected = BaseColorSpectra::predict_color_multi({"#007DB0", "#E7E7DE"}, {50, 50});
    REQUIRE(manager.mixed_filaments().back().display_color == expected);
    const std::string serialized = manager.serialize_custom_entries();
    bundle.project_config.set_key_value("mixed_filament_definitions", new ConfigOptionString(serialized));
    bundle.prints.get_edited_preset().config.set_key_value("mixed_filament_definitions", new ConfigOptionString(serialized));
    bundle.update_multi_material_filament_presets();
    REQUIRE(manager.mixed_filaments().back().display_color == expected);

    bundle.set_filament_preset(1, translucent_name);
    CHECK(manager.mixed_filaments().back().display_color ==
          BaseColorSpectra::predict_color_multi({"#007DB0", "#CACEC9"}, {50, 50}));
    bundle.set_filament_preset(1, opaque_name);
    CHECK(manager.mixed_filaments().back().display_color == expected);
    CHECK(manager.serialize_custom_entries() == serialized);

    // Count transactions use a lightweight bundle without the preset catalogue.
    const size_t mixed_count_before_count_change = manager.mixed_filaments().size();
    REQUIRE(bundle.set_num_filaments(3, "#FFFFFF"));
    REQUIRE(bundle.mixed_filaments.mixed_filaments().size() == mixed_count_before_count_change);
    CHECK(bundle.mixed_filaments.mixed_filaments().back().display_color == expected);
    REQUIRE(bundle.update_num_filaments(2));
    REQUIRE(bundle.mixed_filaments.mixed_filaments().size() == mixed_count_before_count_change);
    CHECK(bundle.mixed_filaments.mixed_filaments().back().display_color == expected);

    REQUIRE(bundle.set_num_filaments(3, "#FFFFFF"));
    REQUIRE(bundle.set_num_filaments(2));
    REQUIRE(bundle.mixed_filaments.mixed_filaments().size() == mixed_count_before_count_change);
    CHECK(bundle.mixed_filaments.mixed_filaments().back().display_color == expected);
}
