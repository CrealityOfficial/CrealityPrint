#include <catch2/catch.hpp>

#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Format/DualWall3mf.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Zipper.hpp"
#include "libslic3r/miniz_extension.hpp"

#include <boost/filesystem.hpp>
#include <nlohmann/json.hpp>

#include <cctype>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;

namespace {

constexpr const char *extension_path = "Metadata/creality_dual_wall.json";
constexpr const char *project_config_path = "Metadata/project_settings.config";
using ArchiveEntries = std::map<std::string, std::string>;
using Json = nlohmann::json;

struct TemporaryDirectory {
    boost::filesystem::path path = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("double-wall-3mf-%%%%-%%%%-%%%%");

    TemporaryDirectory() { boost::filesystem::create_directories(path); }
    ~TemporaryDirectory()
    {
        boost::system::error_code ignored;
        boost::filesystem::remove_all(path, ignored);
    }

    std::string file(const std::string &name) const { return (path / name).string(); }
};

ArchiveEntries read_archive(const std::string &path)
{
    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    REQUIRE(open_zip_reader(&archive, path));
    struct CloseReader {
        mz_zip_archive &archive;
        ~CloseReader() { close_zip_reader(&archive); }
    } close {archive};

    ArchiveEntries entries;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&archive); ++i) {
        mz_zip_archive_file_stat stat;
        REQUIRE(mz_zip_reader_file_stat(&archive, i, &stat));
        if (mz_zip_reader_is_file_a_directory(&archive, i))
            continue;
        std::string data(static_cast<size_t>(stat.m_uncomp_size), '\0');
        REQUIRE(mz_zip_reader_extract_to_mem(&archive, i, data.data(), data.size(), 0));
        entries.emplace(stat.m_filename, std::move(data));
    }
    return entries;
}

void write_archive(const std::string &path, const ArchiveEntries &entries)
{
    Zipper zip(path);
    for (const auto &entry : entries)
        zip.add_entry(entry.first, entry.second.data(), entry.second.size());
    zip.finalize();
}

const std::string &archive_entry(const ArchiveEntries &entries, const std::string &name)
{
    const auto it = entries.find(name);
    REQUIRE(it != entries.end());
    return it->second;
}

bool contains_retired_selector(const std::string &text)
{
    const std::string key = "inner_wall_filament";
    for (size_t pos = 0; (pos = text.find(key, pos)) != std::string::npos; pos += key.size()) {
        const size_t end = pos + key.size();
        // Match the retired identifier, without rejecting inner_wall_filaments
        // or inner_wall_filament_references from the retained recipe format.
        if (end == text.size() || (!std::isalnum(static_cast<unsigned char>(text[end])) && text[end] != '_'))
            return true;
    }
    return false;
}

// A three-edge split with just one colored child. Keep the other three children
// unpainted so flattening the annotation cannot accidentally pass this test.
std::string subdivided_paint(unsigned int filament)
{
    REQUIRE(filament > 0);
    REQUIRE(filament < 18);
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string bit_order = "3000";
    if (filament >= 3) {
        bit_order += 'C';
        bit_order += hex[filament - 3];
    } else {
        bit_order += hex[filament << 2];
    }
    return std::string(bit_order.rbegin(), bit_order.rend());
}

template <class Config> Json config_fingerprint(const Config &config)
{
    Json result = Json::object();
    for (const std::string &key : config.keys())
        result[key] = config.opt_serialize(key);
    return result;
}

Json model_fingerprint(const Model &model)
{
    Json objects = Json::array();
    for (const ModelObject *object : model.objects) {
        Json volumes = Json::array();
        for (const ModelVolume *volume : object->volumes) {
            Json paint = Json::array();
            for (size_t face = 0; face < volume->mesh().its.indices.size(); ++face)
                paint.push_back(volume->mmu_segmentation_facets.get_triangle_as_string(int(face)));
            volumes.push_back({{"config", config_fingerprint(volume->config)},
                               {"paint", std::move(paint)}});
        }
        Json ranges = Json::array();
        for (const auto &range : object->layer_config_ranges)
            ranges.push_back({{"lo", range.first.first}, {"hi", range.first.second},
                              {"config", config_fingerprint(range.second)}});
        objects.push_back({{"config", config_fingerprint(object->config)},
                           {"volumes", std::move(volumes)}, {"ranges", std::move(ranges)}});
    }
    return objects;
}

template <class Config> void assign_roles(Config &config, int wall, int infill)
{
    config.set_key_value("wall_filament", new ConfigOptionInt(wall));
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(infill));
    config.set_key_value("solid_infill_filament", new ConfigOptionInt(wall));
}

struct DualWallProject {
    TemporaryDirectory directory;
    Model model;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    PlateData plate;
    const std::vector<std::string> colors {"#FFFFFF", "#0055AA"};
    std::string definitions;

    DualWallProject()
    {
        model.set_backup_path(directory.file("source-backup"));
        config.set_num_extruders(2);
        config.set_num_filaments(2);
        config.set_key_value("nozzle_diameter", new ConfigOptionFloats({0.4, 0.4}));
        config.set_key_value("filament_diameter", new ConfigOptionFloats({1.75, 1.75}));
        config.set_key_value("filament_colour", new ConfigOptionStrings(colors));
        config.set_key_value("filament_type", new ConfigOptionStrings({"PLA", "PLA"}));
        config.set_key_value("support_filament_nozzle_mapping", new ConfigOptionBool(true));
        config.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
        config.set_key_value("filament_map", new ConfigOptionInts({1, 2}));
        config.set_key_value("filament_map_2", new ConfigOptionInts(build_filament_map_2({1, 2})));
        config.set_key_value("filament_volume_map", new ConfigOptionInts({0, 0}));

        MixedFilamentManager manager;
        manager.add_custom_filament(1, 1, 0, colors);  // owner F3, stable ID 1
        manager.add_custom_filament(1, 2, 50, colors); // hidden helper F4
        manager.add_custom_filament(1, 2, 33, colors); // ordinary F5 -> legacy F3
        auto &rows = manager.mixed_filaments();
        rows[0].inner_wall_filaments = {4};
        rows[1].internal = true;
        rows[1].inner_wall_owner_stable_id = rows[0].stable_id;
        rows[2].manual_pattern = "112";
        definitions = manager.serialize_custom_entries();
        config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));
        assign_roles(config, 3, 5);

        ModelObject *object = model.add_object();
        object->name = "dual-wall-object";
        object->config.set_key_value("extruder", new ConfigOptionInt(3));
        assign_roles(object->config, 5, 3);
        ModelVolume *volume = object->add_volume(make_cube(10, 10, 10));
        volume->name = "ordinary-volume";
        volume->config.set_key_value("extruder", new ConfigOptionInt(5));
        assign_roles(volume->config, 3, 5);
        volume->mmu_segmentation_facets.set_triangle_from_string(0, subdivided_paint(3));
        volume->mmu_segmentation_facets.set_triangle_from_string(1, subdivided_paint(5));
        ModelVolume *other_volume = object->add_volume(make_cube(5, 5, 5));
        other_volume->name = "dual-wall-volume";
        other_volume->config.set_key_value("extruder", new ConfigOptionInt(3));
        auto &range = object->layer_config_ranges[{1.0, 2.0}];
        range.set_key_value("extruder", new ConfigOptionInt(5));
        assign_roles(range, 5, 3);
        model.add_default_instances();

        plate.plate_index = 0;
        plate.plate_name = "test-plate";
        plate.objects_and_instances.emplace_back(0, 0);
        plate.config.set_key_value("first_layer_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
        plate.config.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
        plate.config.set_key_value("first_layer_print_sequence", new ConfigOptionInts({3, 5}));
        plate.config.set_key_value("other_layers_print_sequence", new ConfigOptionInts({1, 10, 5, 3}));
        plate.config.set_key_value("other_layers_print_sequence_nums", new ConfigOptionInt(1));
    }

    std::string save(bool split = false, const std::string &name = "project.3mf")
    {
        const std::string path = directory.file(name);
        StoreParams params;
        params.path = path.c_str();
        params.model = &model;
        params.config = &config;
        params.plate_data_list = {&plate};
        params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence;
        if (split)
            params.strategy = params.strategy | SaveStrategy::SplitModel;
        REQUIRE(store_bbs_3mf(params));
        return path;
    }
};

struct LoadedProject {
    Model model;
    DynamicPrintConfig config;
    PlateDataPtrs plates;
    std::vector<Preset *> presets;
    std::vector<std::string> unknown_settings;

    ~LoadedProject()
    {
        release_PlateData_list(plates);
        for (Preset *preset : presets)
            delete preset;
    }
};

std::unique_ptr<LoadedProject> load_archive(const std::string &path, const TemporaryDirectory &directory)
{
    auto result = std::make_unique<LoadedProject>();
    result->model.set_backup_path(directory.file(
        boost::filesystem::unique_path("import-%%%%-%%%%").string()));
    ConfigSubstitutionContext substitutions {ForwardCompatibilitySubstitutionRule::Enable};
    bool is_bbl = false;
    Semver version;
    REQUIRE(load_bbs_3mf(path.c_str(), &result->config, &substitutions, &result->model,
                         &result->plates, &result->presets, &is_bbl, &version, nullptr,
                         LoadStrategy::LoadModel | LoadStrategy::LoadConfig |
                             LoadStrategy::AddDefaultInstances | LoadStrategy::Silence));
    result->unknown_settings = std::move(substitutions.unrecogized_keys);
    return result;
}

template <class Config> int filament_option(const Config &config, const std::string &key)
{
    const auto *option = dynamic_cast<const ConfigOptionInt *>(config.option(key));
    REQUIRE(option != nullptr);
    return option->value;
}

std::string definitions_from(const DynamicPrintConfig &config)
{
    const auto *option = config.option<ConfigOptionString>("mixed_filament_definitions");
    REQUIRE(option != nullptr);
    return option->value;
}

template <class Config> void check_roles(const Config &config, int wall, int infill, int solid = -1)
{
    CHECK(filament_option(config, "wall_filament") == wall);
    CHECK(filament_option(config, "sparse_infill_filament") == infill);
    CHECK(filament_option(config, "solid_infill_filament") == (solid < 0 ? wall : solid));
    CHECK_FALSE(config.has("inner_wall_filament"));
}

void check_loaded_project(const LoadedProject &loaded, const DualWallProject &source, bool restored,
                          int global_wall_override = -1)
{
    const int owner = restored ? 3 : 1;
    const int ordinary = restored ? 5 : 3;
    check_roles(loaded.config, global_wall_override < 0 ? owner : global_wall_override, ordinary, owner);
    MixedFilamentManager manager;
    manager.load_custom_entries(definitions_from(loaded.config), source.colors);
    REQUIRE(manager.mixed_filaments().size() == (restored ? 3 : 1));
    if (restored) {
        CHECK(definitions_from(loaded.config) == source.definitions);
        CHECK(manager.mixed_filaments()[0].inner_wall_filaments == std::vector<unsigned int>{4});
        CHECK(manager.mixed_filaments()[1].internal);
        CHECK(manager.mixed_filaments()[1].inner_wall_owner_stable_id == 1);
    }
    const auto *ordinary_mix = manager.mixed_filament_from_id(unsigned(ordinary), 2);
    REQUIRE(ordinary_mix != nullptr);
    CHECK(ordinary_mix->component_a == 1);
    CHECK(ordinary_mix->component_b == 2);
    CHECK(ordinary_mix->manual_pattern == "112");
    CHECK_FALSE(ordinary_mix->internal);

    REQUIRE(loaded.model.objects.size() == 1);
    const ModelObject &object = *loaded.model.objects.front();
    CHECK(filament_option(object.config, "extruder") == owner);
    check_roles(object.config, ordinary, owner);
    REQUIRE(object.volumes.size() == 2);
    CHECK(filament_option(object.volumes[0]->config, "extruder") == ordinary);
    check_roles(object.volumes[0]->config, owner, ordinary);
    CHECK(filament_option(object.volumes[1]->config, "extruder") == owner);
    CHECK(object.volumes[0]->mmu_segmentation_facets.get_triangle_as_string(0) == subdivided_paint(owner));
    CHECK(object.volumes[0]->mmu_segmentation_facets.get_triangle_as_string(1) == subdivided_paint(ordinary));
    REQUIRE(object.layer_config_ranges.size() == 1);
    const auto &range = *object.layer_config_ranges.begin();
    CHECK(range.first.first == Approx(1.0));
    CHECK(range.first.second == Approx(2.0));
    CHECK(filament_option(range.second, "extruder") == ordinary);
    check_roles(range.second, ordinary, owner);

    REQUIRE(loaded.plates.size() == 1);
    const auto *first = loaded.plates[0]->config.option<ConfigOptionInts>("first_layer_print_sequence");
    const auto *other = loaded.plates[0]->config.option<ConfigOptionInts>("other_layers_print_sequence");
    REQUIRE(first != nullptr);
    REQUIRE(other != nullptr);
    CHECK(first->values == std::vector<int>{owner, ordinary});
    CHECK(other->values == std::vector<int>{1, 10, ordinary, owner});
    CHECK(filament_option(loaded.plates[0]->config, "other_layers_print_sequence_nums") == 1);
}

void check_standard_archive(const ArchiveEntries &entries, const DualWallProject &source)
{
    const Json config = Json::parse(archive_entry(entries, project_config_path));
    REQUIRE(config.at("mixed_filament_definitions").is_string());
    const std::string definitions = config.at("mixed_filament_definitions").get<std::string>();
    MixedFilamentManager manager;
    manager.load_custom_entries(definitions, source.colors);
    REQUIRE(manager.mixed_filaments().size() == 1);
    const auto &ordinary = manager.mixed_filaments().front();
    CHECK(ordinary.component_a == 1);
    CHECK(ordinary.component_b == 2);
    CHECK(ordinary.manual_pattern == "112");
    // The pre-double-wall parser treats unknown tags as a manual pattern and
    // then discards the whole pattern. Check the actual legacy payload too.
    std::istringstream fields(definitions);
    std::string token;
    while (std::getline(fields, token, ',')) {
        if (!token.empty()) {
            CHECK(token.front() != 'h');
            CHECK(token.front() != 'n');
            CHECK(token.front() != 'k');
        }
    }
    CHECK_FALSE(config.contains("inner_wall_filament"));
    CHECK_FALSE(contains_retired_selector(archive_entry(entries, "Metadata/model_settings.config")));
    CHECK_FALSE(contains_retired_selector(archive_entry(entries, "Metadata/layer_config_ranges.xml")));
    CHECK(config.at("wall_filament") == "1");
    CHECK(config.at("sparse_infill_filament") == "3");
}

} // namespace

TEST_CASE("Double-wall 3MF stores a legacy fallback and restores every filament scope", "[3mf][DoubleWall3MF]")
{
    const bool split = GENERATE(false, true);
    CAPTURE(split);
    DualWallProject source;
    const Json before_config = config_fingerprint(source.config);
    const Json before_model = model_fingerprint(source.model);
    const Json before_plate = config_fingerprint(source.plate.config);
    const std::string path = source.save(split);
    CHECK(config_fingerprint(source.config) == before_config);
    CHECK(model_fingerprint(source.model) == before_model);
    CHECK(config_fingerprint(source.plate.config) == before_plate);

    const ArchiveEntries entries = read_archive(path);
    check_standard_archive(entries, source);
    CHECK(archive_entry(entries, "[Content_Types].xml").find("/Metadata/creality_dual_wall.json") != std::string::npos);
    const Json extension = Json::parse(archive_entry(entries, extension_path));
    CHECK(extension.at("schema") == "creality.dual_wall");
    CHECK(extension.at("version") == 1);
    REQUIRE(extension.contains("entries"));
    CHECK_FALSE(extension.at("entries").empty());
    if (split) {
        bool has_split_model = false;
        for (const auto &entry : entries)
            has_split_model |= entry.first.find("3D/Objects/") == 0;
        CHECK(has_split_model);
    }
    const auto loaded = load_archive(path, source.directory);
    check_loaded_project(*loaded, source, true);
    for (const ModelObject *object : loaded->model.objects)
        for (const ModelVolume *volume : object->volumes)
            CHECK(volume->source.input_file == path);

    // A restored project must survive an ordinary save, including projects
    // initially stored with split geometry. Each imported model owns a unique
    // backup directory, so exporting it cannot overwrite the source's files.
    CHECK(loaded->model.get_backup_path() != source.model.get_backup_path());
    const std::string saved_again_path = source.directory.file("saved-again.3mf");
    StoreParams saved_again;
    saved_again.path = saved_again_path.c_str();
    saved_again.model = &loaded->model;
    saved_again.config = &loaded->config;
    saved_again.plate_data_list = loaded->plates;
    saved_again.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence;
    REQUIRE(store_bbs_3mf(saved_again));
    const ArchiveEntries saved_again_entries = read_archive(saved_again_path);
    check_standard_archive(saved_again_entries, source);
    REQUIRE(saved_again_entries.count(extension_path) == 1);
    const auto loaded_again = load_archive(saved_again_path, source.directory);
    CHECK(loaded_again->model.get_backup_path() != loaded->model.get_backup_path());
    check_loaded_project(*loaded_again, source, true);

    ArchiveEntries legacy = entries;
    REQUIRE(legacy.erase(extension_path) == 1);
    const std::string legacy_path = source.directory.file("without-extension.3mf");
    write_archive(legacy_path, legacy);
    const auto fallback = load_archive(legacy_path, source.directory);
    check_loaded_project(*fallback, source, false);
}

TEST_CASE("Old inner-wall selectors are discarded before a 3MF is saved again", "[3mf][DoubleWall3MF][InnerWallFilamentRemoved]")
{
    const bool with_extension = GENERATE(false, true);
    CAPTURE(with_extension);
    DualWallProject source;
    Preset process(Preset::TYPE_PRINT, "legacy-inner-wall-process");
    process.config.set_key_value("print_settings_id", new ConfigOptionString(process.name));
    assign_roles(process.config, 3, 5);

    // Start with a complete normal export, then restore its original bytes
    // before adding the retired selector. Backup exports reference external
    // meshes and cannot serve as standalone legacy project fixtures.
    const std::string original_path = source.directory.file("original.3mf");
    StoreParams original;
    original.path = original_path.c_str();
    original.model = &source.model;
    original.config = &source.config;
    original.plate_data_list = {&source.plate};
    original.project_presets = {&process};
    original.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence;
    REQUIRE(store_bbs_3mf(original));
    const auto restored_original = restore_dual_wall_3mf(original_path);
    REQUIRE(restored_original != nullptr);
    ArchiveEntries entries = read_archive(restored_original->path);
    REQUIRE(entries.count(extension_path) == 0);
    for (const auto &entry : entries) {
        CAPTURE(entry.first);
        CHECK_FALSE(contains_retired_selector(entry.second));
    }

    for (const char *name : {project_config_path, "Metadata/process_settings_1.config"}) {
        Json config = Json::parse(archive_entry(entries, name));
        config["inner_wall_filament"] = "4";
        config["different_settings_to_system"] = Json::array({"wall_filament;inner_wall_filament;sparse_infill_filament"});
        entries[name] = config.dump();
    }
    std::string &model_settings = entries.at("Metadata/model_settings.config");
    const std::string wall_marker = "<metadata key=\"wall_filament\"";
    const std::string old_metadata = "<metadata key=\"inner_wall_filament\" value=\"4\"/>\n";
    size_t inserted = 0;
    for (size_t pos = 0; (pos = model_settings.find(wall_marker, pos)) != std::string::npos; ++inserted) {
        model_settings.insert(pos, old_metadata);
        pos += old_metadata.size() + wall_marker.size();
    }
    REQUIRE(inserted == 2); // Object and first part each have a wall override.
    std::string &ranges = entries.at("Metadata/layer_config_ranges.xml");
    const size_t option = ranges.find("<option ");
    REQUIRE(option != std::string::npos);
    ranges.insert(option, "<option opt_key=\"inner_wall_filament\">4</option>");

    const std::string legacy_path = source.directory.file("legacy-selector.3mf");
    write_archive(legacy_path, entries);
    if (with_extension) {
        std::string error;
        REQUIRE(make_dual_wall_3mf_compatible(legacy_path, source.config, error));
        REQUIRE(read_archive(legacy_path).count(extension_path) == 1);
    }
    const auto loaded = load_archive(legacy_path, source.directory);
    check_loaded_project(*loaded, source, true);
    CHECK(loaded->unknown_settings.empty());
    REQUIRE(loaded->presets.size() == 1);
    CHECK_FALSE(loaded->presets.front()->config.has("inner_wall_filament"));
    CHECK(loaded->presets.front()->loading_substitutions == nullptr);
    check_roles(loaded->presets.front()->config, 3, 5);

    const std::string saved_path = source.directory.file("retired-selector-removed.3mf");
    StoreParams saved;
    saved.path = saved_path.c_str();
    saved.model = &loaded->model;
    saved.config = &loaded->config;
    saved.plate_data_list = loaded->plates;
    saved.project_presets = loaded->presets;
    saved.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence;
    REQUIRE(store_bbs_3mf(saved));
    const ArchiveEntries saved_entries = read_archive(saved_path);
    check_standard_archive(saved_entries, source);
    REQUIRE(saved_entries.count("Metadata/process_settings_1.config") == 1);
    REQUIRE(saved_entries.count(extension_path) == 1);
    for (const auto &entry : saved_entries) {
        CAPTURE(entry.first);
        CHECK_FALSE(contains_retired_selector(entry.second));
    }
    const auto reloaded = load_archive(saved_path, source.directory);
    check_loaded_project(*reloaded, source, true);
    REQUIRE(reloaded->presets.size() == 1);
    check_roles(reloaded->presets.front()->config, 3, 5);
}

TEST_CASE("Unsupported or damaged double-wall 3MF extensions use the complete fallback", "[3mf][DoubleWall3MF]")
{
    DualWallProject source;
    ArchiveEntries entries = read_archive(source.save());
    Json extension = Json::parse(archive_entry(entries, extension_path));

    SECTION("unknown version") {
        extension["version"] = 999;
        entries[extension_path] = extension.dump();
    }
    SECTION("invalid JSON") {
        entries[extension_path] = "{invalid-json";
    }
    SECTION("missing restoration entries") {
        REQUIRE(extension.erase("entries") == 1);
        entries[extension_path] = extension.dump();
    }
    SECTION("one non-project restoration entry is missing") {
        auto &patch_entries = extension.at("entries");
        auto missing = patch_entries.begin();
        while (missing != patch_entries.end() && missing.key() == project_config_path)
            ++missing;
        REQUIRE(missing != patch_entries.end());
        const std::string missing_name = missing.key();
        CAPTURE(missing_name);
        REQUIRE(extension.at("inventory").at(missing_name).at("patched").get<bool>());
        patch_entries.erase(missing_name);
        REQUIRE(patch_entries.contains(project_config_path));
        entries[extension_path] = extension.dump();
    }
    SECTION("restoration offset is outside the fallback entry") {
        auto &patches = extension.at("entries").at(project_config_path).at("patches");
        REQUIRE_FALSE(patches.empty());
        patches.at(0).at(0) = entries.at(project_config_path).size() + size_t(1);
        entries[extension_path] = extension.dump();
    }
    SECTION("original bytes fail the restoration checksum") {
        auto &patches = extension.at("entries").at(project_config_path).at("patches");
        REQUIRE_FALSE(patches.empty());
        auto &original = patches.at(0).at(2).get_ref<std::string &>();
        REQUIRE_FALSE(original.empty());
        // Preserve the length so that this specifically tests the CRC guard.
        original.front() = original.front() == '{' ? '[' : '{';
        entries[extension_path] = extension.dump();
    }
    SECTION("geometry without paint patches changed") {
        entries = read_archive(source.save(true, "split-project.3mf"));
        extension = Json::parse(archive_entry(entries, extension_path));
        const std::string geometry_path = "3D/3dmodel.model";
        REQUIRE_FALSE(extension.at("entries").contains(geometry_path));
        REQUIRE_FALSE(extension.at("inventory").at(geometry_path).at("patched").get<bool>());
        // Trailing XML whitespace keeps the model readable while changing its
        // archive checksum; no painted triangle or assignment was modified.
        entries.at(geometry_path) += " ";
    }
    SECTION("an old editor changed the fallback project") {
        Json config = Json::parse(archive_entry(entries, project_config_path));
        config["wall_filament"] = "2";
        entries[project_config_path] = config.dump();
    }

    const std::string path = source.directory.file("altered.3mf");
    write_archive(path, entries);
    const auto loaded = load_archive(path, source.directory);
    // Editing a fallback must not resurrect stale original assignments. The
    // unchanged object/volume/range/paint/plate data must also stay downgraded.
    const bool edited_fallback = Json::parse(entries.at(project_config_path)).at("wall_filament") == "2";
    check_loaded_project(*loaded, source, false, edited_fallback ? 2 : -1);
}

TEST_CASE("Ordinary mixed-filament 3MF needs no double-wall extension", "[3mf][DoubleWall3MF]")
{
    DualWallProject source;
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 2, 33, source.colors);
    manager.mixed_filaments()[0].manual_pattern = "112";
    const std::string definitions = manager.serialize_custom_entries();
    source.config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));
    source.config.set_key_value("wall_filament", new ConfigOptionInt(3));
    source.config.set_key_value("sparse_infill_filament", new ConfigOptionInt(3));
    source.config.set_key_value("solid_infill_filament", new ConfigOptionInt(3));
    source.model.clear_objects();
    ModelObject *object = source.model.add_object();
    object->config.set_key_value("extruder", new ConfigOptionInt(3));
    ModelVolume *volume = object->add_volume(make_cube(10, 10, 10));
    volume->mmu_segmentation_facets.set_triangle_from_string(0, subdivided_paint(3));
    source.model.add_default_instances();
    source.plate.config.set_key_value("first_layer_print_sequence", new ConfigOptionInts({3, 1}));
    source.plate.config.set_key_value("other_layers_print_sequence", new ConfigOptionInts({1, 10, 1, 3}));

    const Json before_model = model_fingerprint(source.model);
    const std::string path = source.save();
    const ArchiveEntries entries = read_archive(path);
    CHECK(entries.count(extension_path) == 0);
    CHECK(definitions_from(source.config) == definitions);
    CHECK(model_fingerprint(source.model) == before_model);
    const auto loaded = load_archive(path, source.directory);
    MixedFilamentManager restored;
    restored.load_custom_entries(definitions_from(loaded->config), source.colors);
    REQUIRE(restored.mixed_filaments().size() == 1);
    const auto &row = restored.mixed_filaments().front();
    CHECK(row.component_a == 1);
    CHECK(row.component_b == 2);
    CHECK(row.manual_pattern == "112");
    CHECK(row.stable_id == manager.mixed_filaments().front().stable_id);
    REQUIRE(loaded->model.objects.size() == 1);
    CHECK(filament_option(loaded->model.objects.front()->config, "extruder") == 3);
    REQUIRE(loaded->model.objects.front()->volumes.size() == 1);
    CHECK(loaded->model.objects.front()->volumes.front()->mmu_segmentation_facets.get_triangle_as_string(0) == subdivided_paint(3));

    // Import the same archive as geometry, without adopting its printer or mixtures.
    LoadedProject geometry;
    geometry.model.set_backup_path(source.directory.file("model-only"));
    ConfigSubstitutionContext substitutions {ForwardCompatibilitySubstitutionRule::Enable};
    Semver version;
    bool is_bbl = false;
    ModelOnlyFilamentMap filaments;
    REQUIRE(load_bbs_3mf(path.c_str(), &geometry.config, &substitutions, &geometry.model, &geometry.plates,
                         &geometry.presets, &is_bbl, &version, nullptr, LoadStrategy::LoadModel,
                         nullptr, 0, nullptr, nullptr, nullptr, &filaments));
    CHECK_FALSE(geometry.config.has("mixed_filament_definitions"));
    REQUIRE(geometry.model.objects.size() == 1);
    const auto result = filaments.apply(geometry.model);
    CHECK(result.mixed_removed);
    CHECK(result.required_filaments == 1);
    CHECK(geometry.model.objects.front()->config.extruder() == 1);
    REQUIRE(geometry.model.objects.front()->volumes.size() == 1);
    CHECK(geometry.model.objects.front()->volumes.front()->get_mmu_segmentation_extruders().empty());
}

TEST_CASE("Double-wall fallback preserves layer ranges and custom tool-change semantics", "[3mf][DoubleWall3MF]")
{
    DualWallProject source;
    source.plate.config.set_key_value("first_layer_print_sequence", new ConfigOptionInts({3, 1, 5}));
    std::vector<int> original_other;
    std::vector<int> fallback_other;
    int original_groups = 1;
    int fallback_groups = 1;

    SECTION("duplicate mapped tools are removed within each range") {
        original_other = {1, 10, 3, 1, 5};
        fallback_other = {1, 10, 1, 3};
    }
    SECTION("equally sized groups retain their original layer boundaries") {
        original_groups = fallback_groups = 2;
        original_other = {1, 10, 3, 1, 5, 11, 20, 3, 5, 1};
        fallback_other = {1, 10, 1, 3, 11, 20, 1, 3};
    }
    SECTION("unequal compressed group sizes fall back to automatic order") {
        original_groups = 2;
        fallback_groups = 0;
        original_other = {1, 10, 3, 1, 11, 20, 5, 2};
    }
    source.plate.config.set_key_value("other_layers_print_sequence", new ConfigOptionInts(original_other));
    source.plate.config.set_key_value("other_layers_print_sequence_nums", new ConfigOptionInt(original_groups));

    CustomGCode::Info commands;
    commands.mode = CustomGCode::MultiExtruder;
    commands.gcodes = {
        {0.2, CustomGCode::ToolChange, 3, "", ""},
        {0.4, CustomGCode::ToolChange, 5, "", ""},
        {0.6, CustomGCode::PausePrint, 0, "", "pause"},
        {0.8, CustomGCode::Custom, -1, "", "M400"}};
    source.model.plates_custom_gcodes[0] = commands;
    const Json before_plate = config_fingerprint(source.plate.config);
    const std::string path = source.save();
    CHECK(config_fingerprint(source.plate.config) == before_plate);
    CHECK(source.model.plates_custom_gcodes.at(0) == commands);

    const auto restored = load_archive(path, source.directory);
    REQUIRE(restored->plates.size() == 1);
    const auto &restored_config = restored->plates[0]->config;
    REQUIRE(restored_config.option<ConfigOptionInts>("first_layer_print_sequence") != nullptr);
    REQUIRE(restored_config.option<ConfigOptionInts>("other_layers_print_sequence") != nullptr);
    CHECK(restored_config.option<ConfigOptionInts>("first_layer_print_sequence")->values == std::vector<int>{3, 1, 5});
    CHECK(restored_config.option<ConfigOptionInts>("other_layers_print_sequence")->values == original_other);
    CHECK(filament_option(restored_config, "other_layers_print_sequence_nums") == original_groups);
    REQUIRE(restored->model.plates_custom_gcodes.count(0) == 1);
    CHECK(restored->model.plates_custom_gcodes.at(0) == commands);

    ArchiveEntries entries = read_archive(path);
    REQUIRE(entries.erase(extension_path) == 1);
    const std::string legacy_path = source.directory.file("sequence-fallback.3mf");
    write_archive(legacy_path, entries);
    const auto fallback = load_archive(legacy_path, source.directory);
    REQUIRE(fallback->plates.size() == 1);
    const auto &fallback_config = fallback->plates[0]->config;
    REQUIRE(fallback_config.option<ConfigOptionInts>("first_layer_print_sequence") != nullptr);
    REQUIRE(fallback_config.option<ConfigOptionInts>("other_layers_print_sequence") != nullptr);
    CHECK(fallback_config.option<ConfigOptionInts>("first_layer_print_sequence")->values == std::vector<int>{1, 3});
    CHECK(fallback_config.option<ConfigOptionInts>("other_layers_print_sequence")->values == fallback_other);
    CHECK(filament_option(fallback_config, "other_layers_print_sequence_nums") == fallback_groups);
    commands.gcodes[0].extruder = 1;
    commands.gcodes[1].extruder = 3;
    REQUIRE(fallback->model.plates_custom_gcodes.count(0) == 1);
    CHECK(fallback->model.plates_custom_gcodes.at(0) == commands);
}
