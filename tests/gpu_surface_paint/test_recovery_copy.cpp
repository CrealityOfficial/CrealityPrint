#include "slic3r/GUI/GpuSurfacePaint/Integration/RecoveryCopy.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Preset.hpp"
#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/nowide/args.hpp>
#include <boost/nowide/integration/filesystem.hpp>
#include <iostream>
#include <stdexcept>

using namespace Slic3r;
namespace fs = boost::filesystem;
namespace {
void check(bool value, const std::string& message)
{
    if (!value)
        throw std::runtime_error(message);
}
struct Workspace {
    fs::path path = fs::temp_directory_path() / fs::unique_path("paint-copy-%%%%-%%%%-%%%%");
    Workspace() { check(fs::create_directory(path), "test directory unavailable"); }
    ~Workspace() { boost::system::error_code ec; fs::remove_all(path, ec); }
};
void recovery_copy()
{
    Workspace workspace;
    const auto aux = workspace.path / "backup" / "Auxiliaries";
    fs::create_directories(aux / "documents");
    fs::ofstream(aux / "documents" / "example.txt") << "keep this attachment";
    const auto output = workspace.path / "recovered.3mf";
    const auto existing = workspace.path / "existing.3mf";
    fs::ofstream(existing, std::ios::binary) << "original";
    Model model;
    auto* object = model.add_object();
    object->name = "test";
    object->add_instance();
    for (int i = 0; i < 2; ++i) {
        auto* volume = object->add_volume(make_cube(2 + i, 2, 2));
        volume->name = "part" + std::to_string(i);
        volume->translate(Vec3d(i * 5., 0., 0.));
        volume->mmu_segmentation_facets.set_triangle_from_string(i, "4");
        volume->supported_facets.set_triangle_from_string(i + 1, "8");
        volume->seam_facets.set_triangle_from_string(i + 2, "4");
        volume->fuzzy_skin_facets.set_triangle_from_string(i + 3, "4");
    }
    PlateData plate;
    plate.plate_index = 0;
    plate.plate_name = "Test plate";
    plate.locked = true;
    plate.objects_and_instances.emplace_back(0, 0);
    plate.config.set_key_value("spiral_mode", new ConfigOptionBool(false));
    auto* second = model.add_object();
    second->name = "Second object";
    second->add_instance();
    second->add_volume(make_cube(3, 3, 3))->translate(Vec3d(25., 0., 0.));
    second->config.set_key_value("extruder", new ConfigOptionInt(1));
    PlateData second_plate;
    second_plate.plate_index = 1;
    second_plate.objects_and_instances.emplace_back(1, 0);
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    StoreParams params;
    params.config = &config;
    params.plate_data_list = {&plate, &second_plate};
    const auto& part = *object->volumes[0];
    const auto before = part.mmu_segmentation_facets.get_data();
    const auto guid = part.part_guid();
    std::string error;
    const auto save = [&](const fs::path& path) {
        return GUI::gpu_paint_write_verified_recovery_copy(model, params, path, error, aux);
    };
    check(!save(existing) && fs::file_size(existing) == 8, "existing file overwritten");
    check(!save(aux / "unsafe.3mf"), "recursive backup staging allowed");
    second_plate.objects_and_instances.emplace_back(99, 0);
    check(!save(output) && error == "invalid_input" && !fs::exists(output), "invalid plate admitted");
    second_plate.objects_and_instances.pop_back();
    const bool result = save(output);
    check(result, "copy failed: " + error);
    check(fs::is_regular_file(output) && !save(output), "second save replaced file");
    check(part.mmu_segmentation_facets.get_data() == before && part.part_guid() == guid, "live model mutated");
    check(fs::exists(aux / "documents" / "example.txt"), "live attachments changed");

    // The regular Save flow asks the user before embedding an external
    // SVG. A recovery write cannot silently grant consent or drop the source.
    auto& shape = object->volumes[1]->emboss_shape;
    shape.emplace().svg_file.emplace().file_data = std::make_shared<std::string>("<svg/>");
    const auto svg = workspace.path / "unpublished-svg.3mf";
    check(!save(svg) && error == "unverified_svg" && !fs::exists(svg), "unpublished SVG was not protected");
    shape.reset();

    // A root outside the mesh cannot survive 3MF serialization.
    object->volumes[1]->seam_facets.set_triangle_from_string(9999, "8");
    const auto invalid = workspace.path / "invalid.3mf";
    check(!save(invalid) && error == "paint_mismatch" && !fs::exists(invalid), "lossy copy published");
    for (const auto& entry : fs::directory_iterator(workspace.path))
        check(entry.path().filename().string().find(".paint-") != 0, "stage left behind");
}

// Optional integration run against a supplied native project. The input is
// read-only, both the loader and the recovery writer use temporary directories.
void project_copy(const char* source)
{
    Workspace workspace;
    struct Input {
        Model model;
        StoreParams params;
        ~Input()
        {
            model.set_backup_path("detach");
            release_PlateData_list(params.plate_data_list);
            for (Preset* preset : params.project_presets)
                delete preset;
        }
    } input;
    input.model.set_backup_path((workspace.path / "input").string());
    DynamicPrintConfig config;
    ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::Enable};
    Semver version;
    bool bbl = false;
    BBLProject project;
    auto& params = input.params;
    params.config = &config;
    params.project = &project;
    check(load_bbs_3mf(source, &config, &substitutions, &input.model, &params.plate_data_list,
                       &params.project_presets, &bbl, &version, nullptr, LoadStrategy::LoadModel |
                       LoadStrategy::LoadConfig | LoadStrategy::LoadAuxiliary | LoadStrategy::Silence, &project),
          "project load failed");
    for (auto* plate : params.plate_data_list) {
        for (const auto& pair : plate->obj_inst_map) {
            const auto [idx, id] = pair.second;
            for (size_t i = 0; i < input.model.objects.size(); ++i) {
                const auto& instances = input.model.objects[i]->instances;
                if (idx >= 0 && size_t(idx) < instances.size() && instances[idx]->loaded_id == size_t(id))
                    plate->objects_and_instances.emplace_back(static_cast<int>(i), idx);
            }
        }
        check(plate->objects_and_instances.size() == plate->obj_inst_map.size(), "ambiguous plate membership");
    }
    std::string error;
    const bool result = GUI::gpu_paint_write_verified_recovery_copy(input.model, params, workspace.path / "copy.3mf",
                                                                    error, input.model.get_auxiliary_file_temp_path());
    check(result, "project recovery failed: " + error);
    std::cout << "PASS recovery project objects=" << input.model.objects.size()
              << " plates=" << params.plate_data_list.size() << '\n';
}
} // namespace
int main(int argc, char** argv)
{
    try {
        boost::nowide::args utf8_args(argc, argv);
        boost::nowide::nowide_filesystem();
        recovery_copy();
        if (argc == 2)
            project_copy(argv[1]);
        std::cout << "PASS recovery copy\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
