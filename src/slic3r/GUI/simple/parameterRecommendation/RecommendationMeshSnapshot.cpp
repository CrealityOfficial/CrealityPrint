#include "RecommendationMeshSnapshot.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace Slic3r { namespace GUI { namespace ParameterRecommendation {
namespace fs = boost::filesystem;
using json = nlohmann::json;

json export_mesh_snapshot(const Model& model, const InstanceTarget& target,
                         const Vec3d& plate_origin, const fs::path& directory)
{
    static_assert(sizeof(double) == 8 && sizeof(uint32_t) == 4, "Unsupported snapshot scalar size");
    const uint16_t endian = 1;
    if (*reinterpret_cast<const uint8_t*>(&endian) != 1)
        throw std::runtime_error("Snapshot writer requires little endian scalars");
    if (target.instance_id.empty() || target.object_uid.empty() || target.instance_uid.empty() || !plate_origin.allFinite())
        throw std::invalid_argument("Snapshot requires explicit stable target identity and plate origin");
    const ModelObject* object = nullptr;
    const ModelInstance* instance = nullptr;
    for (const auto* candidate : model.objects)
        if (candidate && std::to_string(candidate->id().id) == target.object_uid) object = candidate;
    if (object)
        for (const auto* candidate : object->instances)
            if (candidate && std::to_string(candidate->id().id) == target.instance_uid) instance = candidate;
    if (!object || !instance)
        throw std::invalid_argument("Recommendation object or instance no longer exists");
    if (fs::exists(directory)) throw std::invalid_argument("Snapshot directory must be new");
    uint64_t vertex_count = 0, face_count = 0;
    for (const auto* volume : object->volumes) {
        if (!volume || !volume->is_model_part()) continue;
        vertex_count += volume->mesh().its.vertices.size();
        face_count += volume->mesh().its.indices.size();
    }
    if (vertex_count < 3 || face_count == 0 || vertex_count > std::numeric_limits<uint32_t>::max())
        throw std::invalid_argument("Empty mesh or snapshot exceeds uint32 indices");
    fs::create_directories(directory);
    fs::ofstream vertices(directory / "vertices.f64le", std::ios::binary);
    fs::ofstream faces(directory / "faces.u32le", std::ios::binary);
    if (!vertices || !faces) throw std::runtime_error("Cannot create mesh snapshot");
    uint64_t offset = 0;
    for (const auto* volume : object->volumes) {
        if (!volume || !volume->is_model_part()) continue;
        const auto& mesh = volume->mesh().its;
        const Transform3d transform = instance->get_matrix() * volume->get_matrix();
        const bool mirrored = transform.linear().determinant() < 0;
        for (const auto& vertex : mesh.vertices) {
            const Vec3d p = transform * vertex.cast<double>() - plate_origin;
            if (!p.allFinite()) throw std::invalid_argument("Non-finite snapshot vertex");
            const std::array<double, 3> xyz{{p.x(), p.y(), p.z()}};
            vertices.write(reinterpret_cast<const char*>(xyz.data()), sizeof(double) * 3);
        }
        for (const auto& face : mesh.indices) {
            std::array<uint32_t, 3> abc;
            for (int i = 0; i < 3; ++i) {
                if (face[i] < 0 || static_cast<size_t>(face[i]) >= mesh.vertices.size())
                    throw std::invalid_argument("Invalid mesh face index");
                abc[i] = static_cast<uint32_t>(offset + face[i]);
            }
            if (mirrored) std::swap(abc[0], abc[1]);
            faces.write(reinterpret_cast<const char*>(abc.data()), sizeof(uint32_t) * 3);
        }
        offset += mesh.vertices.size();
    }
    vertices.close(); faces.close();
    if (!vertices || !faces) throw std::runtime_error("Incomplete mesh snapshot write");
    json metadata = {{"schema_version", "support_mesh_snapshot_v1"}, {"coordinate_frame", "build_plate_mm"},
        {"instance_uid", target.instance_id}, {"native_instance_uid", target.instance_uid}, {"object_uid", target.object_uid},
        {"plate_origin_mm", {plate_origin.x(), plate_origin.y(), plate_origin.z()}},
        {"vertex_count", vertex_count}, {"face_count", face_count},
        {"vertex_format", "little_endian_float64_xyz"}, {"face_format", "little_endian_uint32_abc"}};
    fs::ofstream manifest(directory / "metadata.json.pending", std::ios::binary);
    manifest << metadata.dump(2); manifest.close();
    if (!manifest) throw std::runtime_error("Incomplete snapshot metadata");
    fs::rename(directory / "metadata.json.pending", directory / "metadata.json");
    return metadata;
}
}}}
