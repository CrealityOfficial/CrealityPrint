#include <catch2/catch.hpp>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/AssemblyModelSupport.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;

TEST_CASE("Assembly model sync reconciles prepare-side part state", "[Assembly][Sync]")
{
    Model prepare;
    ModelObject* prepare_object = prepare.add_object();
    prepare_object->add_instance();
    ModelVolume* kept = prepare_object->add_volume(make_cube(10.0, 10.0, 10.0));
    ModelVolume* removed = prepare_object->add_volume(make_cube(8.0, 8.0, 8.0));
    kept->name = "Kept";
    kept->set_part_guid("sync-kept");
    removed->set_part_guid("sync-removed");

    Model assembly(prepare);
    for (ModelVolume* volume : assembly.objects.front()->volumes)
        volume->set_assembly_src_guid(volume->part_guid());

    prepare_object->delete_volume(1);
    kept = prepare_object->volumes.front();
    kept->name = "Renamed";
    kept->set_mesh(make_cube(20.0, 10.0, 10.0));
    kept->set_scaling_factor(Vec3d(2.0, 2.0, 2.0));
    prepare_object->config.set_key_value("extruder", new ConfigOptionInt(2));
    prepare_object->printable = false;
    ModelVolume* added = prepare_object->add_volume(make_cube(4.0, 4.0, 4.0));
    added->name = "Added";
    added->set_part_guid("sync-added");

    const AssemblyModelSyncResult result = sync_assembly_model_from_prepare(assembly, prepare);
    REQUIRE(result.structure_changed);
    REQUIRE(result.mesh_changed);
    REQUIRE(result.scale_changed);
    REQUIRE(result.render_state_changed);
    REQUIRE(result.printable_changed);
    REQUIRE(result.name_changed);
    REQUIRE(assembly.objects.size() == 1);
    REQUIRE(assembly.objects.front()->volumes.size() == 2);

    ModelVolume* synced_kept = nullptr;
    ModelVolume* synced_added = nullptr;
    for (ModelVolume* volume : assembly.objects.front()->volumes) {
        if (volume->assembly_src_guid() == "sync-kept")
            synced_kept = volume;
        else if (volume->assembly_src_guid() == "sync-added")
            synced_added = volume;
        REQUIRE(volume->assembly_src_guid() != "sync-removed");
    }
    REQUIRE(synced_kept != nullptr);
    REQUIRE(synced_added != nullptr);
    REQUIRE(synced_kept->name == "Renamed");
    REQUIRE(synced_kept->get_mesh_shared_ptr() == kept->get_mesh_shared_ptr());
    REQUIRE(synced_kept->get_assemble_transformation().get_scaling_factor().isApprox(Vec3d(2.0, 2.0, 2.0)));
    REQUIRE(synced_kept->extruder_id() == 2);
    REQUIRE_FALSE(synced_kept->printable());
    REQUIRE_FALSE(synced_added->printable());
}

TEST_CASE("Assembly render state writes filament back by part GUID", "[Assembly][Sync]")
{
    Model prepare;
    ModelObject* prepare_object = prepare.add_object();
    prepare_object->add_instance();
    ModelVolume* prepare_volume = prepare_object->add_volume(make_cube(5.0, 5.0, 5.0));
    prepare_volume->set_part_guid("render-guid");
    prepare_object->config.set_key_value("extruder", new ConfigOptionInt(1));

    Model assembly;
    ModelObject* assembly_object = assembly.add_object();
    assembly_object->add_instance();
    ModelVolume* assembly_volume = assembly_object->add_volume(*prepare_volume);
    assembly_volume->set_assembly_src_guid("render-guid");
    assembly_volume->config.set_key_value("extruder", new ConfigOptionInt(3));

    REQUIRE(sync_assembly_render_state(assembly, prepare, false));
    REQUIRE(prepare_object->config.opt_int("extruder") == 3);
    REQUIRE_FALSE(prepare_volume->config.has("extruder"));
}

TEST_CASE("Assembly printable is copied with model volume", "[Assembly][Sync]")
{
    Model source;
    ModelObject* object = source.add_object();
    ModelVolume* volume = object->add_volume(make_cube(2.0, 2.0, 2.0));
    volume->set_printable(false);

    Model copy(source);
    REQUIRE_FALSE(copy.objects.front()->volumes.front()->printable());
}

static BoundingBoxf3 assembly_box(const ModelObject& object)
{
    const auto& volume = *object.volumes.front();
    return volume.mesh().bounding_box().transformed(
        object.instances.front()->get_assemble_transformation().get_matrix() *
        volume.get_assemble_transformation().get_matrix());
}

TEST_CASE("Sequentially added objects follow the existing assembly row", "[Assembly][Layout]")
{
    Model model;
    auto add_cube = [&](double width, double depth) {
        auto* object = model.add_object();
        object->add_volume(make_cube(width, depth, 10.0));
        object->add_instance()->set_offset(Vec3d(120., 90., 10.));
        return object;
    };

    auto* first = add_cube(8., 12.);
    first->instances.front()->set_assemble_offset(Vec3d(50., 70., -20.));
    const BoundingBoxf3 first_box = assembly_box(*first);
    auto* second = add_cube(15., 20.);
    const Transform3d print_pose = second->instances.front()->get_transformation().get_matrix();
    model.set_assembly_pos(second);
    const BoundingBoxf3 second_box = assembly_box(*second);

    auto* third = add_cube(30., 4.);
    model.set_assembly_pos(third);
    const BoundingBoxf3 third_box = assembly_box(*third);
    REQUIRE(second_box.min.x() == Approx(first_box.max.x() + 10.));
    REQUIRE(third_box.min.x() == Approx(second_box.max.x() + 10.));
    REQUIRE(second_box.center().y() == Approx(first_box.center().y()));
    REQUIRE(third_box.center().y() == Approx(first_box.center().y()));
    REQUIRE(second_box.min.z() == Approx(first_box.min.z()));
    REQUIRE(third_box.min.z() == Approx(first_box.min.z()));
    REQUIRE(second->instances.front()->get_transformation().get_matrix().isApprox(print_pose));
    REQUIRE(assembly_box(*first).min.isApprox(first_box.min));

    Model assembly;
    REQUIRE(sync_assembly_model_from_prepare(assembly, model).structure_changed);
    REQUIRE(assembly.objects.size() == model.objects.size());
    for (size_t i = 0; i < model.objects.size(); ++i)
        REQUIRE(assembly_box(*assembly.objects[i]).min.isApprox(assembly_box(*model.objects[i]).min));
}

TEST_CASE("Pasted cubes occupy distinct positions in the assembly row", "[Assembly][Layout]")
{
    Model prepare;
    auto add_cube = [&](const Vec3d& plate_offset) {
        auto* object = prepare.add_object();
        object->add_volume(make_cube(26., 26., 26.));
        object->add_instance()->set_offset(plate_offset);
        prepare.set_assembly_pos(object);
        return object;
    };

    const auto* first = add_cube(Vec3d(130., 130., 13.));
    auto* source = add_cube(Vec3d(157.99977, 141.47472, 13.));
    const auto original_source_box = assembly_box(*source);
    const auto source_guid = source->volumes.front()->ensure_part_guid();

    Model assembly;
    REQUIRE(sync_assembly_model_from_prepare(assembly, prepare).structure_changed);

    Model clipboard;
    auto* clipboard_object = clipboard.add_object();
    clipboard_object->add_volume(*source->volumes.front());
    clipboard_object->add_instance(*source->instances.front());

    const Vec3d pasted_plate_offsets[] = {
        Vec3d(157.999771, 168.474716, 13.),
        Vec3d(184.999771, 141.474716, 13.),
        Vec3d(157.999771, 114.474716, 13.)
    };
    auto previous_box = original_source_box;
    for (const Vec3d& plate_offset : pasted_plate_offsets) {
        auto* copy = prepare.add_object(*clipboard_object);
        copy->instances.front()->set_offset(plate_offset);
        place_prepare_copy_in_assembly(prepare, *copy);

        const auto box = assembly_box(*copy);
        REQUIRE(box.min.x() == Approx(previous_box.max.x() + 10.));
        REQUIRE(box.center().y() == Approx(assembly_box(*first).center().y()));
        REQUIRE(box.min.z() == Approx(assembly_box(*first).min.z()));
        REQUIRE(copy->instances.front()->get_offset().isApprox(plate_offset));
        REQUIRE(copy->volumes.front()->part_guid() != source_guid);
        previous_box = box;
    }

    REQUIRE(source->volumes.front()->part_guid() == source_guid);
    REQUIRE(assembly_box(*source).min.isApprox(original_source_box.min));
    REQUIRE(sync_assembly_model_from_prepare(assembly, prepare).structure_changed);
    REQUIRE(assembly.objects.size() == prepare.objects.size());
    for (size_t i = 0; i < prepare.objects.size(); ++i)
        REQUIRE(assembly_box(*assembly.objects[i]).min.isApprox(assembly_box(*prepare.objects[i]).min));
}

TEST_CASE("An appended assembly retains its internal pose", "[Assembly][Layout]")
{
    Model model;
    auto add_part = [&](const Vec3d& offset) {
        auto* object = model.add_object();
        object->add_volume(make_cube(8., 6., 10.));
        object->add_instance()->set_assemble_offset(offset);
        return object;
    };

    auto* existing = add_part(Vec3d(50., 70., -20.));
    const BoundingBoxf3 existing_box = assembly_box(*existing);
    auto* first_part = add_part(Vec3d(20., -30., 5.));
    auto* second_part = add_part(Vec3d(25., -28., 11.));
    const Vec3d relative_offset = second_part->instances.front()->get_assemble_transformation().get_offset() -
                                  first_part->instances.front()->get_assemble_transformation().get_offset();

    place_appended_assembly(model, 1);
    BoundingBoxf3 added_box = assembly_box(*first_part);
    added_box.merge(assembly_box(*second_part));
    REQUIRE(added_box.min.x() == Approx(existing_box.max.x() + 10.));
    REQUIRE(added_box.center().y() == Approx(existing_box.center().y()));
    REQUIRE(added_box.min.z() == Approx(existing_box.min.z()));
    REQUIRE((second_part->instances.front()->get_assemble_transformation().get_offset() -
             first_part->instances.front()->get_assemble_transformation().get_offset()).isApprox(relative_offset));
    REQUIRE(assembly_box(*existing).min.isApprox(existing_box.min));
}

TEST_CASE("Assembly overview preview defaults to Close while preserving explicit modes", "[Assembly][19077]")
{
    AppConfig app;
    REQUIRE(app.get("enable_assemble_view_preview") == "Close");

    app.set("enable_assemble_view_preview", "");
    app.set_defaults();
    REQUIRE(app.get("enable_assemble_view_preview") == "Close");

    app.set("enable_assemble_view_preview", "Invalid");
    app.set_defaults();
    REQUIRE(app.get("enable_assemble_view_preview") == "Close");

    app.set("enable_assemble_view_preview", "Auto");
    app.set_defaults();
    REQUIRE(app.get("enable_assemble_view_preview") == "Auto");

    app.set("enable_assemble_view_preview", "Open");
    app.set_defaults();
    REQUIRE(app.get("enable_assemble_view_preview") == "Open");

    app.set("enable_assemble_view_preview", "Close");
    app.set_defaults();
    REQUIRE(app.get("enable_assemble_view_preview") == "Close");
}
