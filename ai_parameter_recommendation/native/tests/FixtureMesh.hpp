#pragma once
#include "parameter_recommendation/Geometry.hpp"
#include <fstream>
#include <map>
#include <tuple>

namespace NativeFixture {
using namespace Creality::ParameterRecommendation;
inline Mesh bridge(double span,bool one_sided=false) {
    const std::vector<double> xs=one_sided?std::vector<double>{-2,0,span}:std::vector<double>{-2,0,span,span+2};
    const std::array<double,2> ys={0,8};const std::array<double,3> zs={0,8,10};
    struct Side {int dx,dy,dz;int corners[4][3];};
    const std::array<Side,6> sides={Side{-1,0,0,{{0,0,0},{0,0,1},{0,1,1},{0,1,0}}},Side{1,0,0,{{1,0,0},{1,1,0},{1,1,1},{1,0,1}}},Side{0,-1,0,{{0,0,0},{1,0,0},{1,0,1},{0,0,1}}},Side{0,1,0,{{0,1,0},{0,1,1},{1,1,1},{1,1,0}}},Side{0,0,-1,{{0,0,0},{0,1,0},{1,1,0},{1,0,0}}},Side{0,0,1,{{0,0,1},{1,0,1},{1,1,1},{0,1,1}}}};
    auto occupied=[&](int i,int j,int k){return i>=0 && i<int(xs.size())-1 && j==0 && k>=0 && k<2 && (k==1 || i==0 || !one_sided && i==int(xs.size())-2);};
    Mesh mesh;std::map<std::tuple<double,double,double>,uint32_t> vertices;
    for(int i=0;i<int(xs.size())-1;++i)for(int k=0;k<2;++k)if(occupied(i,0,k))for(const auto& side:sides){if(occupied(i+side.dx,side.dy,k+side.dz))continue;std::array<uint32_t,4> ids;
        for(int c=0;c<4;++c){const auto& q=side.corners[c];auto key=std::make_tuple(xs[i+q[0]],ys[q[1]],zs[k+q[2]]);auto found=vertices.find(key);if(found==vertices.end()){const auto index=uint32_t(mesh.vertices.size());vertices[key]=index;mesh.vertices.emplace_back(std::get<0>(key),std::get<1>(key),std::get<2>(key));ids[c]=index;}else ids[c]=found->second;}
        mesh.faces.emplace_back(ids[0],ids[1],ids[2]);mesh.faces.emplace_back(ids[0],ids[2],ids[3]);
    }
    return mesh;
}
inline void write_snapshot(const fs::path& path,const Mesh& mesh,const std::string& id) {
    fs::create_directories(path);
    {std::ofstream v(path/"vertices.f64le",std::ios::binary),f(path/"faces.u32le",std::ios::binary);for(const auto& p:mesh.vertices)v.write(reinterpret_cast<const char*>(p.data()),24);for(const auto& t:mesh.faces)f.write(reinterpret_cast<const char*>(t.data()),12);if(!v || !f)throw std::runtime_error("Fixture write failed");}
    atomic_json(path/"metadata.json",{{"coordinate_frame","build_plate_mm"},{"instance_uid",id},{"vertex_count",mesh.vertices.size()},{"face_count",mesh.faces.size()},{"vertices_sha256",sha256_file(path/"vertices.f64le")},{"faces_sha256",sha256_file(path/"faces.u32le")}});
}
inline Json request(const std::string& id,size_t faces) {
    return {{"schema_version","support_c_cloud_request.v2"},{"task","single_initial"},{"plate_id","plate-1"},
        {"context",{{"printer","fixture-printer"},{"material","PLA"},{"nozzle_mm",.4},{"layer_height_mm",.2}}},
        {"global_images",Json::object()},{"objects",{{"object-1",{{"triangle_count",faces},{"dimensions_mm",{50,8,10}}}}}},
        {"support_context",{{"schema_version","support_context.v1"},{"request_id",id},{"project_revision","p1"},{"config_revision","c1"},{"pose_revision","r1"},{"target_instance_ids",{"object-1"}},
            {"print_frame",{{"units","mm"},{"build_plane","XY"},{"print_direction","+Z"}}},
            {"current_parameters",{{"enable_support",false},{"support_type","tree(manual)"},{"support_style","tree_organic"},{"support_threshold_angle",30},{"support_top_z_distance",.2},{"support_object_xy_distance",.35},{"support_speed",150.}}}}}};
}
inline Json context(const fs::path& root,const fs::path& snapshot,const Json& req) {
    return {{"schema_version","support_c_local_context.v2"},{"identity",identity(req)},{"snapshot_root",root.u8string()},{"frozen_snapshot",true},
        {"objects",Json::array({Json{{"instance_id","object-1"},{"snapshot",snapshot.u8string()}}})},
        {"local_algorithm_options",{{"support_remove_small_overhang",true},{"support_on_build_plate_only",true}}}};
}
}
