#include <catch2/catch.hpp>

#include "libslic3r/Format/AssemblyStepsJson.hpp"
#include "libslic3r/Format/AssemblyTreeJson.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/miniz_extension.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include <boost/filesystem.hpp>

using namespace Slic3r;

namespace {

struct TestZipEntry
{
    std::string                name;
    std::vector<unsigned char> data;
};

bool inject_invalid_legacy_assemble_items(const boost::filesystem::path &path)
{
    MZ_Archive reader;
    if (!open_zip_reader(&reader.arch, path.string()))
        return false;

    std::vector<TestZipEntry> entries;
    bool model_settings_found = false;
    bool read_ok = true;
    const mz_uint entry_count = mz_zip_reader_get_num_files(&reader.arch);
    for (mz_uint index = 0; index < entry_count && read_ok; ++index) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&reader.arch, index, &stat)) {
            read_ok = false;
            break;
        }
        if (stat.m_is_directory)
            continue;

        size_t extracted_size = 0;
        void *extracted = mz_zip_reader_extract_to_heap(&reader.arch, index, &extracted_size, 0);
        if (extracted == nullptr && extracted_size != 0) {
            read_ok = false;
            break;
        }

        TestZipEntry entry;
        entry.name = stat.m_filename;
        const unsigned char *begin = static_cast<const unsigned char *>(extracted);
        if (extracted_size != 0)
            entry.data.assign(begin, begin + extracted_size);
        mz_free(extracted);

        if (entry.name == "Metadata/model_settings.config") {
            std::string xml(entry.data.begin(), entry.data.end());
            const std::string item_prefix = "<assemble_item object_id=\"";
            const size_t first_item = xml.find(item_prefix);
            const size_t id_begin = first_item == std::string::npos ? std::string::npos : first_item + item_prefix.size();
            const size_t id_end = id_begin == std::string::npos ? std::string::npos : xml.find('\"', id_begin);
            const size_t assemble_end = xml.find("</assemble>");
            if (id_begin == std::string::npos || id_end == std::string::npos || assemble_end == std::string::npos) {
                read_ok = false;
            } else {
                const std::string object_id = xml.substr(id_begin, id_end - id_begin);
                const std::string identity = "1 0 0 0 1 0 0 0 1 0 0 0";
                const std::string invalid_items =
                    "   <assemble_item object_id=\"999999\" instance_id=\"0\" transform=\"" + identity + "\" />\n"
                    "   <assemble_item instance_id=\"0\" transform=\"" + identity + "\" />\n"
                    "   <assemble_item object_id=\"" + object_id + "\" instance_id=\"0\" transform=\"not-a-matrix\" />\n"
                    "   <assemble_item object_id=\"" + object_id + "\" volume_id=\"999999\" transform=\"" + identity + "\" />\n";
                xml.insert(assemble_end, invalid_items);
                entry.data.assign(xml.begin(), xml.end());
                model_settings_found = true;
            }
        }
        entries.emplace_back(std::move(entry));
    }
    const bool reader_closed = close_zip_reader(&reader.arch);
    if (!read_ok || !reader_closed || !model_settings_found)
        return false;

    const boost::filesystem::path rewritten = path.string() + ".rewrite";
    boost::system::error_code ec;
    boost::filesystem::remove(rewritten, ec);
    MZ_Archive writer;
    if (!open_zip_writer(&writer.arch, rewritten.string()))
        return false;

    bool write_ok = true;
    for (const TestZipEntry &entry : entries) {
        if (!mz_zip_writer_add_mem(&writer.arch, entry.name.c_str(), entry.data.data(), entry.data.size(),
                                   MZ_DEFAULT_COMPRESSION)) {
            write_ok = false;
            break;
        }
    }
    if (write_ok)
        write_ok = mz_zip_writer_finalize_archive(&writer.arch) != 0;
    const bool writer_closed = close_zip_writer(&writer.arch);
    if (!write_ok || !writer_closed) {
        boost::filesystem::remove(rewritten, ec);
        return false;
    }

    boost::filesystem::remove(path, ec);
    if (ec)
        return false;
    boost::filesystem::rename(rewritten, path, ec);
    return !ec;
}

} // namespace

TEST_CASE("Assembly part GUID is stable across model copies", "[Assembly][GUID]")
{
    Model model;
    ModelObject* object = model.add_object();
    ModelVolume* volume = object->add_volume(make_cube(10.0, 10.0, 10.0));

    const std::string guid = volume->ensure_part_guid();
    REQUIRE_FALSE(guid.empty());
    REQUIRE(volume->ensure_part_guid() == guid);

    Model copied(model);
    REQUIRE(copied.objects.size() == 1);
    REQUIRE(copied.objects.front()->volumes.size() == 1);
    REQUIRE(copied.objects.front()->volumes.front()->part_guid() == guid);

    const std::string regenerated = volume->ensure_part_guid(true);
    REQUIRE_FALSE(regenerated.empty());
    REQUIRE(regenerated != guid);
}

TEST_CASE("Assembly tree JSON preserves hierarchy and selection state", "[Assembly][JSON]")
{
    AssemblyTreeNodeData root;
    root.id = 10;
    root.uid = "root-guid";
    root.label = "Assembly";
    root.children = {1};

    AssemblyTreeNodeData child;
    child.id = 11;
    child.parent_id = 10;
    child.object_idx = 0;
    child.volume_idx = 0;
    child.uid = "part-guid";
    child.label = "Part";

    AssemblyTreeData source;
    source.nodes = {root, child};
    source.roots = {0};
    source.checked_node_indices = {10, 11};

    AssemblyTreeData restored;
    std::string error;
    REQUIRE(AssemblyTreeData::from_json_string(source.to_json_string(), restored, &error));
    REQUIRE(error.empty());
    REQUIRE(restored.nodes.size() == 2);
    REQUIRE(restored.roots == source.roots);
    REQUIRE(restored.checked_node_indices == source.checked_node_indices);
    REQUIRE(restored.nodes[0].children == root.children);
    REQUIRE(restored.nodes[1].uid == child.uid);
}

TEST_CASE("Assembly step checked UIDs do not bind to an object reusing a deleted index",
          "[Assembly][JSON][Sync]")
{
    std::optional<std::unordered_map<std::string, bool>> checked{
        std::unordered_map<std::string, bool>{
            {"object:0", true},
            {"object:0:volume:0", true},
            {"object:1", true},
            {"object:1:volume:2", true},
            {"legacy-stable-key", true}
        }
    };

    // Object 0 was deleted. The old object 1 survives and shifts to index 0;
    // a subsequently added object may then take index 1.
    REQUIRE(remap_assembly_tree_checked_object_indices(checked, {{1, 0}}, {0}));
    REQUIRE(checked.has_value());
    REQUIRE(checked->count("object:0") == 1);
    REQUIRE(checked->count("object:0:volume:2") == 1);
    REQUIRE(checked->count("object:0:volume:0") == 0);
    REQUIRE(checked->count("object:1") == 0);
    REQUIRE(checked->count("object:1:volume:2") == 0);
    REQUIRE(checked->count("legacy-stable-key") == 1);

    std::optional<std::unordered_map<std::string, bool>> deleted_only{
        std::unordered_map<std::string, bool>{{"object:0", true}, {"object:0:volume:0", true}}
    };
    REQUIRE(remap_assembly_tree_checked_object_indices(deleted_only, {}, {0}));
    REQUIRE(deleted_only->empty());
}

TEST_CASE("Assembly steps and independent model survive JSON round trips", "[Assembly][JSON][Model]")
{
    Model prepare_model;
    ModelObject* prepare_object = prepare_model.add_object();
    prepare_object->name = "Prepare object";
    ModelVolume* prepare_volume = prepare_object->add_volume(make_cube(12.0, 8.0, 4.0));
    prepare_volume->name = "Prepare part";
    prepare_object->add_instance();
    const std::string part_guid = prepare_volume->ensure_part_guid();

    AssemblyStepsTreeData steps;
    AssemblyStepsTreeNode folder;
    folder.type = AssemblyStepsTreeNode::Type::Folder;
    folder.id = 100;
    folder.step = 1;
    folder.name = "Step 1";
    folder.children = {1};
    steps.nodes.push_back(folder);

    AssemblyStepsTreeNode object_node;
    object_node.type = AssemblyStepsTreeNode::Type::Object;
    object_node.name = prepare_object->name;
    object_node.object_idx = 0;
    object_node.object_id = prepare_object->id().id;
    steps.nodes.push_back(object_node);
    steps.roots = {0};

    AssemblyStepsTreeData restored_steps;
    std::string error;
    REQUIRE(AssemblyStepsTreeData::from_json_string(
        steps.to_json_string(), restored_steps, prepare_model, &error));
    REQUIRE(error.empty());
    REQUIRE(restored_steps.nodes.size() == 2);
    REQUIRE(restored_steps.nodes[0].children == folder.children);
    REQUIRE(restored_steps.nodes[1].object_id == prepare_object->id().id);

    Model assembly_model;
    ModelObject* assembly_object = assembly_model.add_object();
    assembly_object->name = "Assembly object";
    ModelVolume* assembly_volume = assembly_object->add_volume(*prepare_volume);
    assembly_volume->set_assembly_src_guid(part_guid);
    Transform3d volume_pose = Transform3d::Identity();
    volume_pose.translate(Vec3d(1.0, 2.0, 3.0));
    assembly_volume->set_assemble_from_transform(volume_pose);

    ModelInstance* assembly_instance = assembly_object->add_instance();
    Transform3d instance_pose = Transform3d::Identity();
    instance_pose.translate(Vec3d(4.0, 5.0, 6.0));
    assembly_instance->set_assemble_from_transform(instance_pose);
    assembly_instance->set_offset_to_assembly(Vec3d(7.0, 8.0, 9.0));

    Model restored_model;
    REQUIRE(assembly_model_from_json_string(
        assembly_model_to_json_string(assembly_model), restored_model, prepare_model, &error));
    REQUIRE(error.empty());
    REQUIRE(restored_model.objects.size() == 1);
    REQUIRE(restored_model.objects.front()->volumes.size() == 1);
    REQUIRE(restored_model.objects.front()->instances.size() == 1);

    const ModelVolume* restored_volume = restored_model.objects.front()->volumes.front();
    const ModelInstance* restored_instance = restored_model.objects.front()->instances.front();
    REQUIRE(restored_volume->assembly_src_guid() == part_guid);
    REQUIRE(restored_volume->get_mesh_shared_ptr() == prepare_volume->get_mesh_shared_ptr());
    REQUIRE(restored_volume->get_assemble_transformation().get_matrix().isApprox(volume_pose));
    REQUIRE(restored_instance->get_assemble_transformation().get_matrix().isApprox(instance_pose));
    REQUIRE(restored_instance->get_offset_to_assembly().isApprox(Vec3d(7.0, 8.0, 9.0)));
}

TEST_CASE("Assembly annotations and part labels survive keyframe JSON round trips", "[Assembly][JSON][Notes]")
{
    KeyFrame source;
    source.id = 1;
    source.name = "Annotated frame";
    source.labels_show_type = LabelsShowType::OnlyModelVolume;
    source.assembly_note.show_part_labels = false;

    ArrowSvgNote connection;
    connection.svg_name = "glue";
    connection.label_size = Vec2d(48.0, 52.0);
    connection.color = {12, 34, 56, 200};
    ArrowSvgRay first_ray;
    first_ray.bound_volumes = {{0, 1}, {2, 0}};
    first_ray.arrow_start_offset = Vec2d(3.0, 4.0);
    first_ray.arrow_end_offset = Vec2d(70.0, -45.0);
    ArrowSvgRay second_ray;
    second_ray.bound_volumes = {{3, 2}};
    second_ray.arrow_start_offset = Vec2d(-5.0, 6.0);
    second_ray.arrow_end_offset = Vec2d(90.0, 15.0);
    connection.rays = {first_ray, second_ray};
    source.assembly_note.arrow_svgs.push_back(connection);

    TextLabelNote text;
    text.text = "Tighten after alignment";
    text.bound_volumes = {{0, 1}};
    text.pos_offset = Vec2d(22.0, -18.0);
    text.size = Vec2d(180.0, 72.0);
    text.color = {255, 240, 230, 255};
    text.background_color = {30, 80, 140, 220};
    source.assembly_note.text_labels.push_back(text);

    CircleNote circle;
    circle.bound_volumes = {{1, 0}};
    circle.pos_offset = Vec2d(11.0, 12.0);
    circle.size = Vec2d(64.0, 66.0);
    circle.color = {200, 20, 30, 255};
    source.assembly_note.circle_notes.push_back(circle);

    RectangleNote rectangle;
    rectangle.bound_volumes = {{2, 3}};
    rectangle.pos_offset = Vec2d(-20.0, 25.0);
    rectangle.size = Vec2d(120.0, 44.0);
    rectangle.color = {40, 180, 90, 180};
    source.assembly_note.rectangle_notes.push_back(rectangle);

    PlainArrowNote arrow;
    arrow.bound_volumes = {{4, 0}};
    arrow.arrow_start_offset = Vec2d(1.5, -2.5);
    arrow.arrow_end_offset = Vec2d(88.0, -33.0);
    arrow.color = {100, 110, 120, 230};
    source.assembly_note.plain_arrows.push_back(arrow);

    PartNumberLabel part_label;
    part_label.object_idx = 4;
    part_label.volume_idx = 2;
    part_label.part_name = "Cover";
    part_label.part_guid = "cover-part-guid";
    part_label.arrow_start_offset = Vec2d(7.0, 8.0);
    part_label.arrow_end_offset = Vec2d(66.0, -55.0);
    part_label.visible = false;
    part_label.in_explosion_state = true;
    source.assembly_note.part_number_labels.push_back(part_label);

    nlohmann::json serialized;
    source.to_json(serialized);
    KeyFrame restored;
    restored.from_json(serialized);

    REQUIRE(restored.id == source.id);
    REQUIRE(restored.name == source.name);
    REQUIRE(restored.labels_show_type == LabelsShowType::OnlyModelVolume);
    REQUIRE_FALSE(restored.assembly_note.show_part_labels);

    REQUIRE(restored.assembly_note.arrow_svgs.size() == 1);
    const ArrowSvgNote &restored_connection = restored.assembly_note.arrow_svgs.front();
    REQUIRE(restored_connection.svg_name == connection.svg_name);
    REQUIRE(restored_connection.label_size.isApprox(connection.label_size));
    REQUIRE(restored_connection.color == connection.color);
    REQUIRE(restored_connection.rays.size() == 2);
    REQUIRE(restored_connection.rays[0].bound_volumes == first_ray.bound_volumes);
    REQUIRE(restored_connection.rays[0].arrow_start_offset.isApprox(first_ray.arrow_start_offset));
    REQUIRE(restored_connection.rays[1].bound_volumes == second_ray.bound_volumes);
    REQUIRE(restored_connection.rays[1].arrow_end_offset.isApprox(second_ray.arrow_end_offset));

    REQUIRE(restored.assembly_note.text_labels.size() == 1);
    const TextLabelNote &restored_text = restored.assembly_note.text_labels.front();
    REQUIRE(restored_text.text == text.text);
    REQUIRE(restored_text.bound_volumes == text.bound_volumes);
    REQUIRE(restored_text.pos_offset.isApprox(text.pos_offset));
    REQUIRE(restored_text.size.isApprox(text.size));
    REQUIRE(restored_text.color == text.color);
    REQUIRE(restored_text.background_color == text.background_color);

    REQUIRE(restored.assembly_note.circle_notes.size() == 1);
    REQUIRE(restored.assembly_note.circle_notes.front().bound_volumes == circle.bound_volumes);
    REQUIRE(restored.assembly_note.circle_notes.front().size.isApprox(circle.size));
    REQUIRE(restored.assembly_note.circle_notes.front().color == circle.color);

    REQUIRE(restored.assembly_note.rectangle_notes.size() == 1);
    REQUIRE(restored.assembly_note.rectangle_notes.front().bound_volumes == rectangle.bound_volumes);
    REQUIRE(restored.assembly_note.rectangle_notes.front().pos_offset.isApprox(rectangle.pos_offset));
    REQUIRE(restored.assembly_note.rectangle_notes.front().color == rectangle.color);

    REQUIRE(restored.assembly_note.plain_arrows.size() == 1);
    REQUIRE(restored.assembly_note.plain_arrows.front().bound_volumes == arrow.bound_volumes);
    REQUIRE(restored.assembly_note.plain_arrows.front().arrow_end_offset.isApprox(arrow.arrow_end_offset));
    REQUIRE(restored.assembly_note.plain_arrows.front().color == arrow.color);

    REQUIRE(restored.assembly_note.part_number_labels.size() == 1);
    const PartNumberLabel &restored_label = restored.assembly_note.part_number_labels.front();
    REQUIRE(restored_label.object_idx == part_label.object_idx);
    REQUIRE(restored_label.volume_idx == part_label.volume_idx);
    REQUIRE(restored_label.part_name == part_label.part_name);
    REQUIRE(restored_label.part_guid == part_label.part_guid);
    REQUIRE(restored_label.arrow_start_offset.isApprox(part_label.arrow_start_offset));
    REQUIRE(restored_label.arrow_end_offset.isApprox(part_label.arrow_end_offset));
    REQUIRE_FALSE(restored_label.visible);
    REQUIRE(restored_label.in_explosion_state);
}
TEST_CASE("Assembly JSON rejects unknown schemas without replacing valid state", "[Assembly][JSON][Compatibility]")
{
    std::string error;

    AssemblyTreeData tree;
    tree.roots = {42};
    REQUIRE_FALSE(AssemblyTreeData::from_json_string(
        R"({"version":2,"roots":[],"nodes":[]})", tree, &error));
    REQUIRE(error.find("unsupported assembly tree version") != std::string::npos);
    REQUIRE(tree.roots == std::vector<int>{42});

    Model prepare_model;
    AssemblyStepsTreeData steps;
    steps.roots = {7};
    error.clear();
    REQUIRE_FALSE(AssemblyStepsTreeData::from_json_string(
        R"({"version":2.0,"items":[]})", steps, prepare_model, &error));
    REQUIRE(error.find("unsupported assembly steps version") != std::string::npos);
    REQUIRE(steps.roots == std::vector<int>{7});

    Model assembly_model;
    assembly_model.add_object();
    error.clear();
    REQUIRE_FALSE(assembly_model_from_json_string(
        R"({"version":2,"nodes":[]})", assembly_model, prepare_model, &error));
    REQUIRE(error.find("unsupported assembly model version") != std::string::npos);
    REQUIRE(assembly_model.objects.size() == 1);

    // Rebind a real part so the parser reaches the malformed instance offset.
    prepare_model.add_object()->add_volume(make_cube(1.0, 1.0, 1.0))->set_part_guid("payload-part");
    error.clear();
    REQUIRE_FALSE(assembly_model_from_json_string(
        R"({"version":1,"nodes":[{"nodes":[{"volume":"payload-part"}],"instances":[{"offset_to_assembly":["bad",0,0]}]}]})",
        assembly_model, prepare_model, &error));
    REQUIRE(error.find("invalid assembly model payload") != std::string::npos);
    REQUIRE(assembly_model.objects.size() == 1);
}

TEST_CASE("Assembly JSON accepts legacy unversioned documents and rejects missing payload arrays",
          "[Assembly][JSON][Compatibility]")
{
    std::string error;
    AssemblyTreeData tree;
    REQUIRE(AssemblyTreeData::from_json_string(R"({"roots":[],"nodes":[]})", tree, &error));
    REQUIRE_FALSE(AssemblyTreeData::from_json_string(R"({"version":1})", tree, &error));
    REQUIRE(error == "assembly tree nodes must be an array");

    Model prepare_model;
    AssemblyStepsTreeData steps;
    error.clear();
    REQUIRE(AssemblyStepsTreeData::from_json_string(
        R"({"items":[]})", steps, prepare_model, &error));
    REQUIRE_FALSE(AssemblyStepsTreeData::from_json_string(
        R"({"version":1.1})", steps, prepare_model, &error));
    REQUIRE(error == "assembly steps items must be an array");

    Model assembly_model;
    error.clear();
    REQUIRE(assembly_model_from_json_string(
        R"({"nodes":[]})", assembly_model, prepare_model, &error));
    REQUIRE_FALSE(assembly_model_from_json_string(
        R"({"version":1})", assembly_model, prepare_model, &error));
    REQUIRE(error == "assembly model nodes must be an array");
}

TEST_CASE("Assembly model handles missing source GUIDs without leaving empty objects",
          "[Assembly][JSON][Compatibility]")
{
    Model prepare_model;
    ModelObject *prepare_object = prepare_model.add_object();
    ModelVolume *prepare_volume = prepare_object->add_volume(make_cube(4.0, 5.0, 6.0));
    prepare_volume->set_part_guid("known-part-guid");

    Model retained_model;
    retained_model.add_object()->name = "retained";
    std::string error;
    REQUIRE_FALSE(assembly_model_from_json_string(
        R"({"version":1,"nodes":[{"name":"stale","nodes":[{"volume":"missing-part-guid"}]}]})",
        retained_model, prepare_model, &error));
    REQUIRE(error == "assembly model could not rebind any volume GUID to the prepare model");
    REQUIRE(retained_model.objects.size() == 1);
    REQUIRE(retained_model.objects.front()->name == "retained");

    Model partially_restored;
    error.clear();
    REQUIRE(assembly_model_from_json_string(
        R"({"version":1,"nodes":[{"name":"empty","nodes":[{"volume":"missing-part-guid"}]},{"name":"valid","nodes":[{"volume":"known-part-guid"},{"name":"missing-guid"}]}]})",
        partially_restored, prepare_model, &error));
    REQUIRE(partially_restored.objects.size() == 1);
    REQUIRE(partially_restored.objects.front()->name == "valid");
    REQUIRE(partially_restored.objects.front()->volumes.size() == 1);
    REQUIRE(partially_restored.objects.front()->volumes.front()->assembly_src_guid() == "known-part-guid");
    REQUIRE(partially_restored.objects.front()->instances.size() == 1);
}

TEST_CASE("Assembly steps reject excessive nesting without replacing valid state",
          "[Assembly][JSON][Safety]")
{
    AssemblyStepJson document;
    auto retained_item = std::make_shared<AssembleSingleInfo>();
    retained_item->name = "retained";
    document.set_items({retained_item});

    nlohmann::json root = {
        {"version", 1.1},
        {"items", nlohmann::json::array()}
    };
    nlohmann::json nested = {
        {"type", "sub"},
        {"children", nlohmann::json::array()}
    };
    nlohmann::json *current = &nested;
    for (size_t depth = 1; depth <= 128; ++depth) {
        current->at("children").push_back({
            {"type", "sub"},
            {"children", nlohmann::json::array()}
        });
        current = &current->at("children").back();
    }
    root.at("items").push_back(std::move(nested));

    std::string error;
    REQUIRE_FALSE(document.load_from_string(root.dump(), &error));
    REQUIRE(error == "assembly steps nesting exceeds the depth safety limit");
    REQUIRE(document.get_items().size() == 1);
    REQUIRE(document.get_items().front()->name == "retained");
}

TEST_CASE("Assembly metadata files are independently optional in 3MF", "[Assembly][3MF][Compatibility]")
{
    struct Scenario {
        const char *name;
        std::string tree;
        std::string steps;
        std::string assembly_model;
    };
    const std::vector<Scenario> scenarios = {
        {"ordinary 3MF", {}, {}, {}},
        {"tree only", R"({"version":1,"roots":[],"nodes":[]})", {}, {}},
        {"steps only", {}, R"({"version":1.1,"items":[]})", {}},
        {"assembly model only", {}, {}, R"({"version":1,"nodes":[]})"}
    };

    for (const Scenario &scenario : scenarios) {
        CAPTURE(scenario.name);
        struct Temp3mf {
            boost::filesystem::path path = boost::filesystem::temp_directory_path() /
                                           boost::filesystem::unique_path("assembly-optional-%%%%-%%%%.3mf");
            ~Temp3mf()
            {
                boost::system::error_code ec;
                boost::filesystem::remove(path, ec);
                boost::filesystem::remove(path.string() + ".tmp", ec);
            }
        } temp;

        Model model;
        ModelObject *object = model.add_object();
        ModelVolume *volume = object->add_volume(make_cube(3.0, 4.0, 5.0));
        object->add_instance();
        volume->set_part_guid("optional-metadata-part-guid");
        model.set_assembly_tree_json_str(scenario.tree);
        model.set_assembly_steps_json_str(scenario.steps);
        model.set_assembly_model_json_str(scenario.assembly_model);

        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        StoreParams params;
        const std::string path_string = temp.path.string();
        params.path = path_string.c_str();
        params.model = &model;
        params.config = &config;
        params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
        REQUIRE(store_bbs_3mf(params));

        Model loaded;
        DynamicPrintConfig loaded_config = DynamicPrintConfig::full_print_config();
        ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::Enable);
        PlateDataPtrs plates;
        std::vector<Preset *> presets;
        bool is_bbl_3mf = false;
        Semver file_version;
        const LoadStrategy strategy = LoadStrategy::LoadModel | LoadStrategy::LoadConfig |
                                      LoadStrategy::AddDefaultInstances | LoadStrategy::Silence;
        const bool loaded_ok = load_bbs_3mf(path_string.c_str(), &loaded_config, &substitutions, &loaded,
                                            &plates, &presets, &is_bbl_3mf, &file_version, nullptr, strategy);
        release_PlateData_list(plates);
        for (Preset *preset : presets)
            delete preset;

        REQUIRE(loaded_ok);
        REQUIRE(loaded.get_assembly_tree_json_str() == scenario.tree);
        REQUIRE(loaded.get_assembly_steps_json_str() == scenario.steps);
        REQUIRE(loaded.get_assembly_model_json_str() == scenario.assembly_model);
        REQUIRE(loaded.objects.size() == 1);
        REQUIRE(loaded.objects.front()->volumes.size() == 1);
        REQUIRE(loaded.objects.front()->volumes.front()->part_guid() == "optional-metadata-part-guid");
    }
}

TEST_CASE("Assembly metadata survives a 3MF round trip", "[Assembly][3MF]")
{
    struct Temp3mf
    {
        boost::filesystem::path path = boost::filesystem::temp_directory_path() /
                                       boost::filesystem::unique_path("assembly-%%%%-%%%%.3mf");
        ~Temp3mf()
        {
            boost::system::error_code ec;
            boost::filesystem::remove(path, ec);
            boost::filesystem::remove(path.string() + ".tmp", ec);
        }
    } temp;

    Model model;
    ModelObject *object = model.add_object();
    ModelVolume *volume = object->add_volume(make_cube(6.0, 7.0, 8.0));
    ModelInstance *instance = object->add_instance();
    volume->set_part_guid("prepare-part-guid");
    Transform3d volume_pose = Transform3d::Identity();
    volume_pose.translate(Vec3d(2.0, 3.0, 4.0));
    volume->set_assemble_from_transform(volume_pose);
    Transform3d instance_pose = Transform3d::Identity();
    instance_pose.translate(Vec3d(11.0, 12.0, 13.0));
    const Vec3d instance_offset(1.5, 2.5, 3.5);
    instance->set_assemble_from_transform(instance_pose);
    instance->set_offset_to_assembly(instance_offset);

    const std::string tree_json = R"({"marker":"assembly-tree"})";
    const std::string steps_json = R"({"marker":"assembly-steps"})";
    const std::string assembly_model_json = R"({"marker":"assembly-model"})";
    model.set_assembly_tree_json_str(tree_json);
    model.set_assembly_steps_json_str(steps_json);
    model.set_assembly_model_json_str(assembly_model_json);

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    StoreParams params;
    const std::string path = temp.path.string();
    params.path = path.c_str();
    params.model = &model;
    params.config = &config;
    params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    REQUIRE(store_bbs_3mf(params));

    Model loaded;
    DynamicPrintConfig loaded_config = DynamicPrintConfig::full_print_config();
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::Enable);
    PlateDataPtrs plates;
    std::vector<Preset *> presets;
    bool is_bbl_3mf = false;
    Semver file_version;
    const LoadStrategy strategy = LoadStrategy::LoadModel | LoadStrategy::LoadConfig |
                                  LoadStrategy::AddDefaultInstances | LoadStrategy::Silence;
    const bool loaded_ok = load_bbs_3mf(path.c_str(), &loaded_config, &substitutions, &loaded,
                                        &plates, &presets, &is_bbl_3mf, &file_version, nullptr, strategy);
    release_PlateData_list(plates);
    for (Preset *preset : presets)
        delete preset;

    REQUIRE(loaded_ok);
    REQUIRE(loaded.get_assembly_tree_json_str() == tree_json);
    REQUIRE(loaded.get_assembly_steps_json_str() == steps_json);
    REQUIRE(loaded.get_assembly_model_json_str() == assembly_model_json);
    REQUIRE(loaded.objects.size() == 1);
    REQUIRE(loaded.objects.front()->volumes.size() == 1);
    const ModelVolume *loaded_volume = loaded.objects.front()->volumes.front();
    REQUIRE(loaded_volume->part_guid() == "prepare-part-guid");
    REQUIRE(loaded_volume->is_assemble_initialized());
    REQUIRE(loaded_volume->get_assemble_transformation().get_matrix().isApprox(volume_pose));
    REQUIRE(loaded.objects.front()->instances.size() == 1);
    ModelInstance *loaded_instance = loaded.objects.front()->instances.front();
    REQUIRE(loaded_instance->is_assemble_initialized());
    REQUIRE(loaded_instance->get_assemble_transformation().get_matrix().isApprox(instance_pose));
    REQUIRE(loaded_instance->get_offset_to_assembly().isApprox(instance_offset));
}

TEST_CASE("Invalid legacy assemble items do not reject 3MF geometry", "[Assembly][3MF][Compatibility]")
{
    struct Temp3mf
    {
        boost::filesystem::path path = boost::filesystem::temp_directory_path() /
                                       boost::filesystem::unique_path("assembly-invalid-legacy-%%%%-%%%%.3mf");
        ~Temp3mf()
        {
            boost::system::error_code ec;
            boost::filesystem::remove(path, ec);
            boost::filesystem::remove(path.string() + ".tmp", ec);
            boost::filesystem::remove(path.string() + ".rewrite", ec);
        }
    } temp;

    Model model;
    ModelObject *object = model.add_object();
    ModelVolume *volume = object->add_volume(make_cube(5.0, 6.0, 7.0));
    ModelInstance *instance = object->add_instance();
    Transform3d volume_pose = Transform3d::Identity();
    volume_pose.translate(Vec3d(4.0, 5.0, 6.0));
    volume->set_assemble_from_transform(volume_pose);
    Transform3d instance_pose = Transform3d::Identity();
    instance_pose.translate(Vec3d(14.0, 15.0, 16.0));
    const Vec3d instance_offset(0.5, 1.5, 2.5);
    instance->set_assemble_from_transform(instance_pose);
    instance->set_offset_to_assembly(instance_offset);

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    StoreParams params;
    const std::string path = temp.path.string();
    params.path = path.c_str();
    params.model = &model;
    params.config = &config;
    params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    REQUIRE(store_bbs_3mf(params));
    REQUIRE(inject_invalid_legacy_assemble_items(temp.path));

    Model loaded;
    DynamicPrintConfig loaded_config = DynamicPrintConfig::full_print_config();
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::Enable);
    PlateDataPtrs plates;
    std::vector<Preset *> presets;
    bool is_bbl_3mf = false;
    Semver file_version;
    const LoadStrategy strategy = LoadStrategy::LoadModel | LoadStrategy::LoadConfig |
                                  LoadStrategy::AddDefaultInstances | LoadStrategy::Silence;
    const bool loaded_ok = load_bbs_3mf(path.c_str(), &loaded_config, &substitutions, &loaded,
                                        &plates, &presets, &is_bbl_3mf, &file_version, nullptr, strategy);
    release_PlateData_list(plates);
    for (Preset *preset : presets)
        delete preset;

    REQUIRE(loaded_ok);
    REQUIRE(loaded.objects.size() == 1);
    REQUIRE(loaded.objects.front()->volumes.size() == 1);
    REQUIRE(loaded.objects.front()->instances.size() == 1);
    const ModelVolume *loaded_volume = loaded.objects.front()->volumes.front();
    ModelInstance *loaded_instance = loaded.objects.front()->instances.front();
    REQUIRE(loaded_volume->is_assemble_initialized());
    REQUIRE(loaded_volume->get_assemble_transformation().get_matrix().isApprox(volume_pose));
    REQUIRE(loaded_instance->is_assemble_initialized());
    REQUIRE(loaded_instance->get_assemble_transformation().get_matrix().isApprox(instance_pose));
    REQUIRE(loaded_instance->get_offset_to_assembly().isApprox(instance_offset));
}

TEST_CASE("STEP import hierarchy maps objects and part GUIDs into the assembly tree", "[Assembly][STEP]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->name = "STEP subassembly";
    ModelVolume *first = object->add_volume(make_cube(2.0, 2.0, 2.0));
    ModelVolume *second = object->add_volume(make_cube(3.0, 3.0, 3.0));
    first->name = "First part";
    second->name = "Second part";
    first->set_part_guid("step-part-1");
    second->set_part_guid("step-part-2");

    StepImportTreeNode root;
    root.id = 1;
    root.name = "Root assembly";
    root.component_count = 1;
    root.children = {2};

    StepImportTreeNode leaf;
    leaf.id = 2;
    leaf.parent_id = 1;
    leaf.name = "Imported component";
    leaf.has_shape = true;
    leaf.model_object_idx = 0;
    leaf.model_volume_indices = {0, 1};
    leaf.part_guids = {"step-part-1", "step-part-2"};

    std::vector<StepImportTreeNode> imported_nodes{root, leaf};
    append_step_import_tree_to_assembly(model, imported_nodes, {0});

    const AssemblyTreeData &tree = model.get_assembly_tree_data();
    REQUIRE(tree.nodes.size() == 4);
    REQUIRE(tree.roots == std::vector<int>{0});
    REQUIRE(tree.nodes[0].children == std::vector<int>{1});
    REQUIRE_FALSE(tree.nodes[1].selectable);
    REQUIRE(tree.nodes[1].children == std::vector<int>{2, 3});
    REQUIRE(tree.nodes[2].object_idx == 0);
    REQUIRE(tree.nodes[2].volume_idx == 0);
    REQUIRE(tree.nodes[2].uid.find("step-part-1") != std::string::npos);
    REQUIRE(tree.nodes[3].volume_idx == 1);
    REQUIRE(tree.nodes[3].uid.find("step-part-2") != std::string::npos);
    REQUIRE_FALSE(model.get_assembly_tree_json_str().empty());

    model.step_import_path = "fixture.step";
    model.step_import_tree_nodes = imported_nodes;
    Model copied(model);
    REQUIRE(copied.step_import_path == model.step_import_path);
    REQUIRE(copied.step_import_tree_nodes.size() == 2);
    REQUIRE(copied.step_import_tree_nodes[1].part_guids == leaf.part_guids);
}


TEST_CASE("Consecutive STEP imports keep independent assembly roots and UIDs", "[Assembly][STEP]")
{
    Model model;
    for (int object_idx = 0; object_idx < 2; ++object_idx) {
        ModelObject *object = model.add_object();
        object->name = "Imported object " + std::to_string(object_idx + 1);
        ModelVolume *volume = object->add_volume(make_cube(2.0 + object_idx, 3.0, 4.0));
        volume->name = "Imported part " + std::to_string(object_idx + 1);
        volume->set_part_guid("consecutive-step-part-" + std::to_string(object_idx + 1));
    }

    auto make_import_tree = [](const std::string &root_name, const std::string &part_guid) {
        StepImportTreeNode root;
        root.id = 1;
        root.name = root_name;
        root.component_count = 1;
        root.children = {2};

        StepImportTreeNode leaf;
        leaf.id = 2;
        leaf.parent_id = 1;
        leaf.name = root_name + " part";
        leaf.has_shape = true;
        leaf.model_object_idx = 0;
        leaf.model_volume_indices = {0};
        leaf.part_guids = {part_guid};
        return std::vector<StepImportTreeNode>{root, leaf};
    };

    append_step_import_tree_to_assembly(
        model, make_import_tree("First STEP", "consecutive-step-part-1"), {0});
    append_step_import_tree_to_assembly(
        model, make_import_tree("Second STEP", "consecutive-step-part-2"), {1});

    const AssemblyTreeData &tree = model.get_assembly_tree_data();
    REQUIRE(tree.nodes.size() == 4);
    REQUIRE(tree.roots == std::vector<int>{0, 2});
    REQUIRE(tree.nodes[0].uid == "step:1");
    REQUIRE(tree.nodes[1].uid == "step:2");
    REQUIRE(tree.nodes[2].uid == "step:3");
    REQUIRE(tree.nodes[3].uid == "step:4");
    REQUIRE(tree.nodes[1].object_idx == 0);
    REQUIRE(tree.nodes[1].volume_idx == 0);
    REQUIRE(tree.nodes[3].object_idx == 1);
    REQUIRE(tree.nodes[3].volume_idx == 0);
    REQUIRE(tree.nodes[0].children == std::vector<int>{1});
    REQUIRE(tree.nodes[2].children == std::vector<int>{3});
    REQUIRE(tree.checked_node_indices.size() == 4);
}