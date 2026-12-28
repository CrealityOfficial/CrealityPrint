#include "RecommendationMeshSnapshot.hpp"
#include "RecommendationComputeClient.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <iostream>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI::ParameterRecommendation;
using json = nlohmann::json;
namespace fs = boost::filesystem;
void require(bool test, const char* text) { if (!test) throw std::runtime_error(text); }
json read_json(const fs::path& p) { fs::ifstream in(p); json v; in >> v; return v; }
int main(int argc, char** argv)
{
    try {
        if (argc != 3) throw std::invalid_argument("native_adapter <worker-executable> <fixture-directory>");
        const fs::path root=argv[2];
        Model model;
        auto* object=model.add_object();
        auto* volume=object->add_volume(make_cube(10,20,30));
        volume->set_offset(Vec3d(2,3,4));
        auto* instance=object->add_instance();
        instance->set_offset(Vec3d(100,200,0));
        instance->set_mirror(Vec3d(-1,1,1));
        InstanceTarget target{"native-target",std::to_string(object->id().id),std::to_string(instance->id().id)};
        const auto metadata=export_mesh_snapshot(model,target,Vec3d(90,190,0),root/"native-mesh");
        require(metadata.at("face_count")==12,"Cube face count");
        fs::ifstream bin(root/"native-mesh/vertices.f64le",std::ios::binary);
        std::array<double,3> first; bin.read(reinterpret_cast<char*>(first.data()),sizeof(double)*3);
        const Vec3d expected=instance->get_matrix()*volume->get_matrix()*volume->mesh().its.vertices[0].cast<double>()-Vec3d(90,190,0);
        require((Vec3d(first[0],first[1],first[2])-expected).norm()<1e-9,"Transform/origin applied once");
        fs::ifstream face_file(root/"native-mesh/faces.u32le",std::ios::binary);
        std::array<uint32_t,3> face; face_file.read(reinterpret_cast<char*>(face.data()),sizeof(uint32_t)*3);
        require(face[0]==static_cast<uint32_t>(volume->mesh().its.indices[0][1]),"Mirrored winding reversed");
        auto bad=target;bad.instance_uid="missing";
        bool rejected=false;
        try {export_mesh_snapshot(model,bad,Vec3d::Zero(),root/"wrong");} catch(const std::invalid_argument&) {rejected=true;}
        require(rejected,"Missing UID rejected without fallback");
        RecommendationComputeClient client(argv[1],root/"native-client-state");
        const auto start=read_json(root/"start.json");
        auto ack=client.start(start.at("request"),start.at("compute_plan"),start.at("local_context"));
        const auto id=ack.at("local_task_id").get<std::string>();
        require(client.get_status(id).at("AI_calls")==0,"Local process never calls AI");
        require(client.capabilities().at("local_fusion")==false,"Calculation-only protocol");
        const auto final=client.stop_and_recommend(id,read_json(root/"stop.json").at("stop_event_id").get<std::string>());
        require(final.at("AI_calls")==0 && final.contains("parameters") && !final.contains("module_result"),"Independent result without final fusion");
        require(client.get_status(id).at("state")=="completed","Status after stop");
        require(client.cancel(id,"terminal-idempotence").at("state")=="completed","Terminal cancel idempotent");
        client.close();
        std::cout << "PASS: native UID/mesh/mirror/origin and C++ worker start/status/stop/cancel/close\n";
        return 0;
    } catch(const std::exception& error) {std::cerr<<error.what()<<'\n';return 1;}
}
