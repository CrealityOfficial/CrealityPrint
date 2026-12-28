#include <catch2/catch.hpp>
#include "libslic3r/BoundingBox.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Format/STL.hpp"
#include <cstdlib>
#include <iostream>

using namespace Slic3r;
using namespace Slic3r::GUI;

TEST_CASE("Supplied project tower preview matches the sliced placement", "[.][TowerPreviewProject]")
{
    const char* input = std::getenv("TOWER_PREVIEW_3MF");
    REQUIRE(input != nullptr);
    if (const char* resources = std::getenv("TOWER_PREVIEW_RESOURCES"))
        set_resources_dir(resources);
    auto config = DynamicPrintConfig::full_print_config();
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::Enable);
    En3mfType type;
    PlateDataPtrs plates;
    std::vector<Preset*> presets;
    Semver version;
    Model model = Model::read_from_archive(input, &config, &substitutions, type,
        LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances,
        &plates, &presets, &version);
    release_PlateData_list(plates);
    for (auto* preset : presets) delete preset;
    REQUIRE_FALSE(model.objects.empty());
    Print print;
    print.apply(model, config);
    const auto used = print.used_physical_extruders();
    std::vector<unsigned int> physical_ids;
    for (unsigned int id : used) physical_ids.push_back(id + 1);
    PartPlate plate(nullptr, Vec3d::Zero(), 400, 400, 400, nullptr, &model);
    plate.set_index(0);
    plate.set_shape({Vec2d(0., 0.), Vec2d(400., 0.), Vec2d(400., 400.), Vec2d(0., 400.)},
                    {}, Vec2d::Zero(), 400.f, 400.f);
    for (size_t obj = 0; obj < model.objects.size(); ++obj)
        for (size_t inst = 0; inst < model.objects[obj]->instances.size(); ++inst)
            REQUIRE(plate.add_instance(int(obj), int(inst), false) == 0);
    const auto preview = plate.estimate_wipe_tower_preview(config, int(physical_ids.size()));
    REQUIRE_FALSE(preview.tower_mesh.empty());
    print.process();
    REQUIRE(print.is_step_done(psWipeTower));
    REQUIRE(print.wipe_tower_data().wipe_tower_mesh_data.has_value());
    const auto& real = *print.wipe_tower_data().wipe_tower_mesh_data;
    auto actual = real.real_wipe_tower_mesh;
    actual.merge(real.real_brim_mesh);
    auto predicted = preview.tower_mesh;
    predicted.merge(preview.brim_mesh);
    const auto a = actual.bounding_box();
    const auto p = predicted.bounding_box();
    std::cout << "Tower predicted local XY: " << p.min.head<2>().transpose() << " -> " << p.max.head<2>().transpose() << '\n'
              << "Tower actual local XY: " << a.min.head<2>().transpose() << " -> " << a.max.head<2>().transpose() << '\n'
              << "Tower saved XY: " << print.config().wipe_tower_x.get_at(0) << ", " << print.config().wipe_tower_y.get_at(0) << '\n';
    if (const char* output = std::getenv("TOWER_PREVIEW_OUTPUT")) {
        store_stl((std::string(output) + "-predicted.stl").c_str(), &predicted, true);
        store_stl((std::string(output) + "-actual.stl").c_str(), &actual, true);
    }
    REQUIRE(print.config().wipe_tower_x.get_at(0) == Approx(config.option<ConfigOptionFloats>("wipe_tower_x")->get_at(0)));
    REQUIRE(print.config().wipe_tower_y.get_at(0) == Approx(config.option<ConfigOptionFloats>("wipe_tower_y")->get_at(0)));
    std::cout << "Tower predicted/actual height: " << p.max.z() << " / " << a.max.z() << '\n';
    REQUIRE(std::abs(a.max.z() - p.max.z()) < 0.25);
    REQUIRE((a.min.head<2>() - p.min.head<2>()).norm() < 0.1);
    REQUIRE((a.max.head<2>() - p.max.head<2>()).norm() < 0.1);
}
