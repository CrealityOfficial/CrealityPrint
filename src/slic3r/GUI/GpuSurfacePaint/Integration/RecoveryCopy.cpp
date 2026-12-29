#include "RecoveryCopy.hpp"

#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Preset.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <algorithm>
#include <array>
#include <memory>
#include <set>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#endif

namespace Slic3r::GUI {
namespace {
namespace fs = boost::filesystem;

// store_bbs_3mf may replace both its output and output.tmp. Keep it entirely in
// an exclusively created directory, including all backup and preset scratch I/O.
struct StagingDirectory {
    fs::path root;
    explicit StagingDirectory(const fs::path& parent)
        : root(parent / fs::unique_path(".paint-%%%%-%%%%-%%%%-%%%%"))
    {
        if (!fs::create_directory(root))
            throw std::runtime_error("Cannot create recovery staging directory");
    }
    ~StagingDirectory()
    {
        boost::system::error_code ignored;
        fs::remove_all(root, ignored);
    }
};

struct ScratchModel {
    Model& model;
    ScratchModel(Model& model, const fs::path& dir) : model(model) { model.set_backup_path(dir.string()); }
    // Do not send our temporary paths to the application's asynchronous backup manager.
    ~ScratchModel() { model.set_backup_path("detach"); }
};

struct ImportedProject {
    Model model;
    DynamicPrintConfig config;
    PlateDataPtrs plates;
    std::vector<Preset*> presets;
    BBLProject project;
    ~ImportedProject()
    {
        release_PlateData_list(plates);
        for (Preset* preset : presets)
            delete preset;
    }
};

bool files_match(const fs::path& a, const fs::path& b)
{
    if (!fs::is_regular_file(b) || fs::file_size(a) != fs::file_size(b))
        return false;
    fs::ifstream left(a, std::ios::binary), right(b, std::ios::binary);
    std::array<char, 16384> x, y;
    while (left && right) {
        left.read(x.data(), x.size());
        right.read(y.data(), y.size());
        if (left.gcount() != right.gcount() || !std::equal(x.begin(), x.begin() + left.gcount(), y.begin()))
            return false;
    }
    return left.eof() && right.eof() && !left.bad() && !right.bad();
}

bool transfer_auxiliaries(const fs::path& source, const fs::path& target, bool verify)
{
    if (fs::is_symlink(source))
        return false;
    if (!fs::exists(source))
        return true;
    if (!verify)
        fs::create_directories(target);
    for (const auto& file : fs::directory_iterator(source)) {
        const fs::path output = target / file.path().filename();
        if (fs::is_symlink(file.symlink_status()))
            return false;
        if (fs::is_directory(file.status())) {
            if (!transfer_auxiliaries(file.path(), output, verify))
                return false;
        } else if (!fs::is_regular_file(file.status()) ||
                   !(verify ? files_match(file.path(), output) : fs::copy_file(file.path(), output)))
            return false;
    }
    return true;
}

bool same_option(const DynamicPrintConfig& source, const DynamicPrintConfig& loaded, const std::string& key)
{
    const auto* a = source.option(key);
    const auto* b = loaded.option(key);
    // The importer normalizes missing assignments to zero and removes
    // zero-valued part overrides. Preserve every explicit assignment.
    if (key == "extruder")
        return (a ? a->getInt() : 0) == (b ? b->getInt() : 0);
    return !a || (b && a->serialize() == b->serialize());
}

bool same_overrides(const ModelConfig& source, const ModelConfig& loaded)
{
    if (!same_option(source.get(), loaded.get(), "extruder"))
        return false;
    for (const auto& key : source.keys())
        if (!same_option(source.get(), loaded.get(), key))
            return false;
    return true;
}

bool same_volume(const ModelVolume& source, const ModelVolume& loaded, std::string& reason)
{
    const auto& a = source.mesh().its;
    const auto& b = loaded.mesh().its;
    reason = "volume_metadata_mismatch";
    if (source.type() != loaded.type() || (!source.name.empty() && source.name != loaded.name) ||
        (!source.part_guid().empty() && source.part_guid() != loaded.part_guid()))
        return false;
    if (source.emboss_shape && source.emboss_shape->svg_file) {
        reason = "unverified_svg";
        if (!loaded.emboss_shape || !loaded.emboss_shape->svg_file) return false;
        const auto& original = *source.emboss_shape->svg_file;
        const auto& restored = *loaded.emboss_shape->svg_file;
        if (!restored.file_data || !original.file_data || original.path_in_3mf != restored.path_in_3mf ||
            *original.file_data != *restored.file_data) return false;
    }
    reason = "volume_config_mismatch";
    if (!same_overrides(source.config, loaded.config))
        return false;
    reason = "topology_mismatch";
    if (a.vertices.size() != b.vertices.size() || a.indices != b.indices)
        return false;
    reason = "surface_color_mismatch";
    if (!source.surface_color_data.equals(loaded.surface_color_data))
        return false;
    // Import may recenter a part or fold a single part's offset into its
    // instances. Verify actual placement, including every instance transform.
    const auto& x = source.get_object()->instances;
    const auto& y = loaded.get_object()->instances;
    const auto world = [](const ModelInstance& instance, const ModelVolume& volume) -> Transform3d {
        return instance.get_matrix() * volume.get_matrix();
    };
    reason = "vertex_mismatch";
    for (size_t j = 0; j < x.size(); ++j) {
        const Transform3d src = world(*x[j], source);
        const Transform3d dst = world(*y[j], loaded);
        for (size_t i = 0; i < a.vertices.size(); ++i) {
            const Vec3d delta = src * a.vertices[i].cast<double>() - dst * b.vertices[i].cast<double>();
            if (!delta.allFinite() || delta.cwiseAbs().maxCoeff() > 1.e-4)
                return false;
        }
    }
    reason = "paint_mismatch";
    return source.mmu_segmentation_facets.get_data() == loaded.mmu_segmentation_facets.get_data() &&
           source.supported_facets.get_data() == loaded.supported_facets.get_data() &&
           source.seam_facets.get_data() == loaded.seam_facets.get_data() &&
           source.fuzzy_skin_facets.get_data() == loaded.fuzzy_skin_facets.get_data();
}

bool same_objects(const Model& source, const Model& loaded, std::string& reason)
{
    if (source.objects.size() != loaded.objects.size())
        return false;
    for (size_t i = 0; i < source.objects.size(); ++i) {
        const ModelObject& a = *source.objects[i];
        const ModelObject& b = *loaded.objects[i];
        reason = "object_mismatch";
        if ((!a.name.empty() && a.name != b.name) || a.instances.size() != b.instances.size() ||
            a.volumes.size() != b.volumes.size() || !same_overrides(a.config, b.config) ||
            a.layer_config_ranges.size() != b.layer_config_ranges.size() ||
            a.layer_height_profile.get() != b.layer_height_profile.get())
            return false;
        for (const auto& range : a.layer_config_ranges) {
            const auto other = b.layer_config_ranges.find(range.first);
            if (other == b.layer_config_ranges.end() || !same_overrides(range.second, other->second))
                return false;
        }
        reason = "instance_mismatch";
        for (size_t j = 0; j < a.instances.size(); ++j) {
            const auto& x = *a.instances[j];
            const auto& y = *b.instances[j];
            if (x.printable != y.printable || x.auto_drop != y.auto_drop)
                return false;
        }
        for (size_t j = 0; j < a.volumes.size(); ++j)
            if (!same_volume(*a.volumes[j], *b.volumes[j], reason))
                return false;
    }
    return true;
}

bool same_project(const Model& source, const StoreParams& params, const ImportedProject& loaded)
{
    const auto& tree = source.get_assembly_tree_data();
    const auto& steps = source.get_assembly_steps_tree_data();
    if (params.project && !params.project->project_model_id.empty() &&
        (params.project->project_model_id != loaded.project.project_model_id ||
         params.project->project_country_code != loaded.project.project_country_code))
        return false;
    if (params.plate_data_list.size() != loaded.plates.size() ||
        (tree.empty() ? source.get_assembly_tree_json_str() : tree.to_json_string()) != loaded.model.get_assembly_tree_json_str() ||
        (steps.empty() ? source.get_assembly_steps_json_str() : steps.to_json_string()) != loaded.model.get_assembly_steps_json_str() ||
        source.get_assembly_model_json_str() != loaded.model.get_assembly_model_json_str())
        return false;
    for (const auto& entry : source.plates_custom_gcodes) {
        const auto it = loaded.model.plates_custom_gcodes.find(entry.first);
        if (!entry.second.gcodes.empty() && (it == loaded.model.plates_custom_gcodes.end() || !(entry.second == it->second)))
            return false;
    }
    for (const char* key : {"printer_settings_id", "print_settings_id", "filament_settings_id",
                            "nozzle_diameter", "layer_height", "filament_colour", "filament_ids",
                            "filament_map", "filament_map_2", "filament_volume_map", "filament_map_mode",
                            "mixed_filament_definitions", "mixed_filament_gradient_mode"})
        if (!same_option(*params.config, loaded.config, key))
            return false;
    const auto preset_ids = [](const std::vector<Preset*>& presets) {
        std::multiset<std::pair<int, std::string>> ids;
        for (const Preset* preset : presets)
            ids.emplace(static_cast<int>(preset->type), preset->name);
        return ids;
    };
    if (preset_ids(params.project_presets) != preset_ids(loaded.presets))
        return false;
    for (size_t i = 0; i < loaded.plates.size(); ++i) {
        const auto& a = *params.plate_data_list[i];
        const auto& b = *loaded.plates[i];
        if (a.plate_index != b.plate_index || a.plate_name != b.plate_name || a.locked != b.locked ||
            a.objects_and_instances.size() != b.obj_inst_map.size())
            return false;
        for (const char* key : {"curr_bed_type", "print_sequence", "first_layer_sequence_choice",
                                "first_layer_print_sequence", "other_layers_sequence_choice",
                                "other_layers_print_sequence", "other_layers_print_sequence_nums", "spiral_mode"})
            if (!same_option(a.config, b.config, key))
                return false;
        std::set<size_t> plate_instance_ids;
        for (const auto& pair : b.obj_inst_map)
            plate_instance_ids.emplace(pair.second.second);
        for (const auto& [obj, inst] : a.objects_and_instances) {
            const size_t id = source.objects[obj]->instances[inst]->id().id;
            if (!plate_instance_ids.erase(id) || id != loaded.model.objects[obj]->instances[inst]->loaded_id)
                return false;
        }
    }
    return true;
}

bool valid_input(const Model& source, const StoreParams& params)
{
    if (!params.config || !params.config->has("filament_colour") || params.plate_data_list.empty() ||
        source.objects.empty() || std::find(params.project_presets.begin(), params.project_presets.end(), nullptr) != params.project_presets.end())
        return false;
    for (const ModelObject* obj : source.objects) {
        if (!obj || obj->instances.empty() || obj->volumes.empty() ||
            std::find(obj->instances.begin(), obj->instances.end(), nullptr) != obj->instances.end())
            return false;
        for (const ModelVolume* volume : obj->volumes)
            if (!volume || volume->mesh().its.indices.empty())
                return false;
    }
    for (size_t i = 0; i < params.plate_data_list.size(); ++i) {
        const auto* plate = params.plate_data_list[i];
        if (!plate || plate->plate_index != static_cast<int>(i))
            return false;
        for (const auto& [obj, inst] : plate->objects_and_instances)
            if (obj < 0 || size_t(obj) >= source.objects.size() ||
                inst < 0 || size_t(inst) >= source.objects[obj]->instances.size())
                return false;
    }
    return true;
}

bool write_snapshot(const Model& source, const StoreParams& params, const fs::path& workspace,
                    const fs::path& archive, const fs::path& auxiliary)
{
    Model snapshot(source);
    ScratchModel scratch(snapshot, workspace);
    if (!transfer_auxiliaries(auxiliary, snapshot.get_auxiliary_file_temp_path(), false))
        return false;
    DynamicPrintConfig config(*params.config);
    BBLProject project;
    if (params.project)
        project = *params.project;
    const std::string filename = archive.string();
    StoreParams store;
    store.path = filename.c_str();
    store.model = &snapshot;
    store.config = &config;
    store.project = &project;
    store.strategy = SaveStrategy::Silence | SaveStrategy::Zip64 | SaveStrategy::FullPathSources |
                     SaveStrategy::SplitModel | SaveStrategy::ShareMesh;
    // Never reuse a potentially stale viewport image or sliced G-code.
    std::vector<std::unique_ptr<PlateData>> plates;
    for (const auto* src : params.plate_data_list) {
        auto plate = std::make_unique<PlateData>();
        plate->plate_index = src->plate_index;
        plate->objects_and_instances = src->objects_and_instances;
        plate->locked = src->locked;
        plate->plate_name = src->plate_name;
        plate->config = src->config;
        store.plate_data_list.push_back(plate.get());
        plates.push_back(std::move(plate));
    }
    // The exporter sets Preset::file to its private working file.
    std::vector<std::unique_ptr<Preset>> presets;
    for (const auto* src : params.project_presets) {
        presets.push_back(std::make_unique<Preset>(*src));
        store.project_presets.push_back(presets.back().get());
    }
    return store_bbs_3mf(store);
}

} // namespace

bool gpu_paint_write_verified_recovery_copy(
    const Model& verified_model, const StoreParams& params, const fs::path& destination,
    std::string& failure_reason, const fs::path& source_auxiliaries) noexcept
{
    try {
        failure_reason = "invalid_input";
        if (!valid_input(verified_model, params) || !source_auxiliaries.is_absolute())
            return false;
        // The normal Save dialog owns consent to embed SVG sources. Do not
        // read external paths or silently publish a geometry-only replacement.
        for (const auto* object : verified_model.objects)
            for (const auto* part : object->volumes)
                if (part->emboss_shape && part->emboss_shape->svg_file) {
                    const auto& svg = *part->emboss_shape->svg_file;
                    if (svg.path_in_3mf.empty() || !svg.file_data) {
                        failure_reason = "unverified_svg";
                        return false;
                    }
                }
        failure_reason = "invalid_or_existing_destination";
        const auto parent = destination.parent_path();
        if (!destination.is_absolute() || !boost::iequals(destination.extension().string(), ".3mf") ||
            !fs::is_directory(parent) || fs::exists(fs::symlink_status(destination)))
            return false;
        // Never stage in the source backup tree, in particular inside Auxiliaries.
        for (auto dir = fs::canonical(parent); ; dir = dir.parent_path()) {
            if (fs::equivalent(dir, source_auxiliaries.parent_path()))
                return false;
            if (dir == dir.parent_path() || dir == dir.root_path())
                break;
        }
        failure_reason = "staging_failed";
        const StagingDirectory staging(parent);
        const fs::path archive = staging.root / "project.3mf";
        failure_reason = "write_failed";
        if (!write_snapshot(verified_model, params, staging.root / "write", archive, source_auxiliaries))
            return false;

        failure_reason = "reload_failed";
        ImportedProject loaded;
        ScratchModel scratch(loaded.model, staging.root / "read");
        ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::Disable};
        Semver version;
        bool is_bbl = false;
        const std::string filename = archive.string();
        if (!bbs_is_creality_3mf(filename.c_str()) ||
            !load_bbs_3mf(filename.c_str(), &loaded.config, &substitutions, &loaded.model, &loaded.plates,
                          &loaded.presets, &is_bbl, &version, nullptr, LoadStrategy::LoadModel |
                          LoadStrategy::LoadConfig | LoadStrategy::LoadAuxiliary | LoadStrategy::Silence, &loaded.project))
            return false;
        failure_reason = "object_count_mismatch";
        if (!same_objects(verified_model, loaded.model, failure_reason))
            return false;
        failure_reason = "project_data_mismatch";
        if (!same_project(verified_model, params, loaded))
            return false;
        failure_reason = "attachment_mismatch";
        if (!transfer_auxiliaries(staging.root / "write" / "Auxiliaries", staging.root / "read" / "Auxiliaries", true))
            return false;
        failure_reason = "publish_failed";
        // The initial existence check is advisory. These same-filesystem operations
        // fail atomically if another writer created the destination during validation.
#ifdef _WIN32
        if (!::MoveFileExW(archive.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH))
            return false;
#else
        fs::create_hard_link(archive, destination);
#endif
        failure_reason.clear();
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace Slic3r::GUI
