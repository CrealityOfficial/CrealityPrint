#include "RecommendationComputeTask.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/PresetBundle.hpp"
#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <chrono>
#include <set>
#include <thread>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#endif

namespace Slic3r { namespace GUI { namespace ParameterRecommendation {
using json = nlohmann::json;
namespace fs = boost::filesystem;
namespace {
json request_identity(const json& request)
{
    const auto& sc = request.at("support_context");
    json result = {{"request_id", sc.at("request_id")}, {"plate_id", request.at("plate_id")},
        {"scope", request.at("task").get<std::string>().find("single_") == 0 ? "single_object" : "plate"}};
    for (const char* key : {"project_revision", "config_revision", "pose_revision"}) result[key] = sc.at(key);
    return result;
}
void publish_json(const fs::path& path, const json& value)
{
    const fs::path pending = path.parent_path() / fs::unique_path(path.filename().string() + ".%%%%%%%%.pending");
    fs::ofstream file(pending, std::ios::binary); file << value.dump(); file.close();
    if (!file) throw std::runtime_error("Cannot publish calculation guard");
#ifdef _WIN32
    for (int attempt = 0; ; ++attempt) {
        if (MoveFileExW(pending.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) break;
        const auto error = GetLastError();
        if (attempt >= 8 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION))
            throw std::runtime_error("Calculation guard replacement failed; old guard preserved");
        std::this_thread::sleep_for(std::chrono::milliseconds(10 * (attempt + 1)));
    }
#else
    fs::rename(pending, path);
#endif
}
}

void update_calculation_guard(const json& context, const json& identity, bool cancelled)
{
    publish_json(fs::path(context.at("current_guard_file").get<std::string>()),
        {{"identity", identity}, {"target_instance_ids", context.at("identity_targets")}, {"cancelled", cancelled}});
}

json capture_calculation_context(Plater& plater, const json& request,
    const std::vector<InstanceTarget>& targets, int plate_index, const fs::path& root)
{
    if (!wxIsMainThread()) throw std::logic_error("Capture meshes on the GUI/model-owning thread");
    auto* plate = plater.get_partplate_list().get_plate(plate_index);
    const auto* bundle = wxGetApp().preset_bundle;
    if (!plate || !bundle) throw std::invalid_argument("Missing actual plate or print configuration");
    const auto& ids = request.at("support_context").at("target_instance_ids");
    if (!ids.is_array() || targets.empty() || ids.size() != targets.size() || request.at("objects").size() != targets.size())
        throw std::invalid_argument("Local target list must exactly match the recommendation request");
    std::set<std::string> expected;
    for (const auto& id : ids) expected.insert(id.get<std::string>());
    if (expected.size() != targets.size()) throw std::invalid_argument("Duplicate target identity");
    const auto& model = plater.model();
    std::vector<const ModelObject*> bound_objects;
    for (const auto& target : targets) {
        if (expected.erase(target.instance_id) != 1 || !request.at("objects").contains(target.instance_id))
            throw std::invalid_argument("Unexpected or duplicate local target");
        int oi = -1, ii = -1;
        for (size_t o = 0; o < model.objects.size(); ++o) {
            const auto* object = model.objects[o];
            if (!object || std::to_string(object->id().id) != target.object_uid) continue;
            oi = static_cast<int>(o);
            for (size_t i = 0; i < object->instances.size(); ++i)
                if (std::to_string(object->instances[i]->id().id) == target.instance_uid) ii = static_cast<int>(i);
        }
        if (oi < 0 || ii < 0 || !plate->contain_instance(oi, ii))
            throw std::invalid_argument("Calculation target is not on the requested plate");
        bound_objects.push_back(model.objects[oi]);
    }
    if (fs::exists(root)) throw std::invalid_argument("Calculation snapshot root must be new");
    fs::create_directories(root);
    const auto config = bundle->full_config_secure();
    const auto option_bool = [&config,plate](const ModelObject* object, const char* key) {
        const ConfigOption* value = object ? object->config.option(key) : nullptr;
        if (!value) value = plate->config()->option(key);
        if (!value) value = config.option(key);
        const auto* boolean = dynamic_cast<const ConfigOptionBool*>(value);
        if (!boolean) throw std::invalid_argument(std::string("Missing actual local option: ") + key);
        return boolean->value;
    };
    json options = json::object(), rows = json::array();
    for (const char* key : {"support_remove_small_overhang", "support_on_build_plate_only"}) options[key] = option_bool(nullptr, key);
    for (size_t i = 0; i < targets.size(); ++i) {
        const auto directory = root / ("mesh-" + std::to_string(i));
        const auto metadata = export_mesh_snapshot(model, targets[i], plate->get_origin(), directory);
        const auto& request_object = request.at("objects").at(targets[i].instance_id);
        // Total Agent may omit optional geometry statistics in its unchanged module input.
        if (request_object.contains("triangle_count") && metadata.at("face_count") != request_object.at("triangle_count"))
            throw std::invalid_argument("Mesh changed since recommendation input capture");
        json actual = json::object();
        for (const char* key : {"support_remove_small_overhang", "support_on_build_plate_only"}) actual[key] = option_bool(bound_objects[i], key);
        rows.push_back({{"id", std::to_string(i)}, {"instance_id", targets[i].instance_id},
            {"snapshot", fs::absolute(directory).string()}, {"face_count", metadata.at("face_count")}, {"print_context", actual}});
    }
    json context = {{"schema_version", "support_c_local_context.v2"}, {"identity", request_identity(request)},
        {"snapshot_root", fs::absolute(root).string()}, {"current_guard_file", fs::absolute(root / "current_guard.json").string()},
        {"identity_targets", ids}, {"objects", rows}, {"local_algorithm_options", options}};
    update_calculation_guard(context, context.at("identity"), false);
    publish_json(root / "local_context.json", context);
    return context;
}
}}}
