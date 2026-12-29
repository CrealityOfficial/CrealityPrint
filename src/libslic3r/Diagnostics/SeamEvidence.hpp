#pragma once

// Included only by SeamPlacer.cpp: this format is diagnostic evidence, not a baseline.
#if defined(SLIC3R_DIAGNOSTICS_FINGERPRINT_ENABLED)
#include <nlohmann/json.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <map>

namespace Slic3r { namespace Diagnostics { namespace SeamEvidence {
using Json = nlohmann::json;
inline const char* root() { static const char* p = std::getenv("CREALITY_SEAM_EVIDENCE_DIR"); return p; }
inline unsigned bits(float value) { unsigned out; static_assert(sizeof(out)==sizeof(value), "float size"); std::memcpy(&out,&value,sizeof(out)); return out; }
inline uint64_t bits(double value) { uint64_t out; static_assert(sizeof(out)==sizeof(value), "double size"); std::memcpy(&out,&value,sizeof(out)); return out; }
inline Json vec(const Vec3f& value) { return Json::array({bits(value.x()),bits(value.y()),bits(value.z())}); }
inline Json xy(const Point& p) { return Json::array({p.x(),p.y()}); }
inline std::mutex& mutex() { static std::mutex m; return m; }
inline std::string directory(const PrintObject& object) {
    const auto& objects=object.print()->objects();
    const auto found=std::find(objects.begin(),objects.end(),&object);
    if(found==objects.end())throw std::runtime_error("evidence object is not owned by print");
    return std::string(root())+"/plate-"+std::to_string(object.print()->get_plate_index()+1)+"-object-"+std::to_string(found-objects.begin());
}
inline void write(const std::string& path,const Json& value) {
    boost::filesystem::create_directories(boost::filesystem::path(path).parent_path());
    const std::string temporary=path+".tmp";
    boost::nowide::ofstream file(temporary,std::ios::binary|std::ios::trunc);file<<value.dump();file.close();
    if(!file)throw std::runtime_error("cannot write seam evidence: "+path);
    // Publish only fully written JSON. All paths belong to this run's unique evidence directory.
    boost::filesystem::remove(path);
    boost::filesystem::rename(temporary,path);
}
inline void error(const char* message) noexcept {
    try { if(root()){std::lock_guard<std::mutex> lock(mutex());boost::filesystem::create_directories(root());boost::nowide::ofstream f(std::string(root())+"/errors.log",std::ios::app);f<<message<<'\n';} }catch(...){}
}
inline Json candidates(const PrintObjectSeamData& data) {
    Json layers=Json::array();
    for(const auto& layer:data.layers){
        Json perimeters=Json::array(),points=Json::array();std::map<const SeamPlacerImpl::Perimeter*,size_t> ids;
        for(const auto& p:layer.perimeters){ids[&p]=perimeters.size();perimeters.push_back({{"start",p.start_index},{"end",p.end_index},{"selected",p.seam_index},{"candidates",p.candidate_seam_indexs},{"width",bits(p.flow_width)},{"role",p.loop_role?int(*p.loop_role):-1},{"finalized",p.finalized},{"final",vec(p.final_seam_position)}});}
        for(const auto& p:layer.points)points.push_back({{"position",vec(p.position)},{"perimeter",ids.at(&p.perimeter)},{"visibility",bits(p.visibility)},{"overhang",bits(p.overhang)},{"embedding",bits(p.embedded_distance)},{"angle",bits(p.local_ccw_angle)},{"type",int(p.type)},{"central",p.central_enforcer}});
        layers.push_back({{"perimeters",perimeters},{"points",points}});
    }return layers;
}
inline void capture(const PrintObject& object,const PrintObjectSeamData& data,bool aligned) noexcept {
    if(!root())return;
    try {
        Json value={{"schema",2},{"stage",aligned?"aligned":"before_selection"},{"layers",candidates(data)}};
        if(!aligned){value["seam_position"]=int(object.config().seam_position.value);value["staggered_inner_seams"]=bool(object.config().staggered_inner_seams.value);value["raft_layers"]=object.slicing_parameters().raft_layers();value["slice_z"]=Json::array();for(const auto* layer:object.layers())value["slice_z"].push_back(layer->slice_z);value["note"]="float/double fields are IEEE bit integers; unsupported_dist is omitted because it is not used to choose/map/project seams and is uninitialized on the first layer";}
        write(directory(object)+(aligned?"/aligned.json":"/input.json"),value);
    }catch(const std::exception& ex){error(ex.what());}catch(...){error("candidate capture failed");}
}
inline Json loop_data(const ExtrusionLoop& loop) {
    Json paths=Json::array();
    for(const auto& p:loop.paths){
        Json points=Json::array(),fittings=Json::array();for(const auto& point:p.polyline.points)points.push_back(xy(point));
        for(const auto& f:p.polyline.fitting_result){
            Json v={{"type",int(f.path_type)}};
            if(f.path_type!=EMovePathType::Noop_move){v["start"]=f.start_point_index;v["end"]=f.end_point_index;
                if(f.path_type==EMovePathType::Arc_move_cw||f.path_type==EMovePathType::Arc_move_ccw){const auto& a=f.arc_data;v["is_arc"]=a.is_arc;if(a.is_arc)v["arc"]={{"center",xy(a.center)},{"radius",bits(a.radius)},{"length",bits(a.length)},{"angle",bits(a.angle_radians)},{"polar_start",bits(a.polar_start_theta)},{"polar_end",bits(a.polar_end_theta)},{"start",xy(a.start_point)},{"end",xy(a.end_point)},{"direction",int(a.direction)}};}
            }fittings.push_back(std::move(v));
        }
        Json value={{"role",int(p.role())},{"xy",points},{"fitting",fittings},{"flow",bits(p.mm3_per_mm)},{"width",bits(p.width)},{"height",bits(p.height)},{"overhang",bits(p.overhang_degree)},{"curve",p.curve_degree},{"can_reverse",p.can_reverse()}};
        value["xyz"]=nullptr;if(p.path3()){value["xyz"]=Json::array();for(const auto& q:p.path3()->polyline3().points)value["xyz"].push_back({q.x(),q.y(),q.z()});}
        paths.push_back(std::move(value));
    }return {{"loop_role",int(loop.loop_role())},{"paths",paths}};
}
class Loop {
    const ExtrusionLoop* m_loop=nullptr;std::string m_path;Json m_data;
public:
    Loop(const PrintObject& object,size_t layer,const ExtrusionLoop& loop,const Point& last,bool external_first) noexcept {
        if(!root()||layer!=0)return;
        try {
            const auto dir=directory(object);size_t id;
            {std::lock_guard<std::mutex> lock(mutex());static std::map<std::string,size_t> calls;id=calls[dir]++;}
            m_path=dir+"/loop-"+std::to_string(id)+".json";
            m_data={{"schema",2},{"layer",layer},{"call",id},{"last",xy(last)},{"external_first",external_first},{"input",loop_data(loop)},{"complete",false}};
            write(m_path,m_data);m_loop=&loop;
        }catch(const std::exception& ex){error(ex.what());}catch(...){error("loop input capture failed");}
    }
    void choice(size_t closest,size_t selected,const Vec3f& position) noexcept {
        if(!m_loop)return;try{m_data["choice"]={{"closest",closest},{"selected",selected},{"position",vec(position)}};}catch(...){error("choice capture failed");}
    }
    void projected(const Point& point) noexcept {if(m_loop)try{m_data["projected"]=xy(point);}catch(...){error("projection capture failed");}}
    ~Loop() noexcept {
        if(!m_loop)return;
        try {m_data["output"]=loop_data(*m_loop);m_data["complete"]=m_data.contains("choice")&&m_data.contains("projected");write(m_path,m_data);}catch(const std::exception& ex){error(ex.what());}catch(...){error("loop output capture failed");}
    }
};
}}}
#endif
