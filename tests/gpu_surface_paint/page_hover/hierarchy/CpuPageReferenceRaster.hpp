#pragma once
// Test-only: two observations at the actual Painter layer of the SAME default
// framebuffer. Float geometry is independently decoded; candidate-boundary
// provenance is separate from the complete selector oracle. The reference is NOT
// a candidate draw/latency/Swap receipt. Requires a current GL context for release.
#include <glad/gl.h>
#include "CpuPageGpuProbe.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace Slic3r::GUI::PageHoverTest::large_oracle {
class CpuPageReferenceRaster final {
    using Json=nlohmann::json;
    using Clock=std::chrono::steady_clock;
    static constexpr uint64_t cpu_reserve=8ull<<20,gpu_limit=32ull<<20,tile_bytes=1ull<<20;
    static constexpr uint64_t magic=0x00323346524f5043ull;
    struct Charge {
        // The reference survives two GUI frames, so its fixed global reservation
        // must never attach to a temporary query's thread-local scope.
        template<class F> static void independent(F&& action){auto*& current=surface_paint_host_memory_scope();auto* old=current;current=nullptr;
            try{action();current=old;}catch(...){current=old;throw;}}
        Charge(){independent([]{surface_paint_host_memory().acquire(cpu_reserve,SurfacePaintHostMemoryKind::Scratch);});}
        ~Charge(){independent([]{surface_paint_host_memory().release(cpu_reserve,SurfacePaintHostMemoryKind::Scratch);});}
    };
    // These are all states mutated by upload, draw, and readback. Raster states
    // are inherited unchanged and fingerprinted across the two observations.
    struct DrawGuard {
        GLint program=0,vao=0,array=0;
        DrawGuard(){glGetIntegerv(GL_CURRENT_PROGRAM,&program);glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&vao);glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&array);}
        ~DrawGuard(){glUseProgram(GLuint(program));glBindVertexArray(GLuint(vao));glBindBuffer(GL_ARRAY_BUFFER,GLuint(array));}
    };
    struct ReadGuard {
        GLint read_fbo=0,read_buffer=0,target_buffer=0,pack_buffer=0;GLint draw=0;
        static constexpr std::array<GLenum,8> fields{GL_PACK_ALIGNMENT,GL_PACK_ROW_LENGTH,GL_PACK_SKIP_ROWS,GL_PACK_SKIP_PIXELS,
            GL_PACK_IMAGE_HEIGHT,GL_PACK_SKIP_IMAGES,GL_PACK_SWAP_BYTES,GL_PACK_LSB_FIRST};
        std::array<GLint,8> pack{};
        ReadGuard(){
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read_fbo);glGetIntegerv(GL_READ_BUFFER,&read_buffer);
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING,&pack_buffer);
            for(size_t i=0;i<fields.size();++i)glGetIntegerv(fields[i],&pack[i]);
            glBindFramebuffer(GL_READ_FRAMEBUFFER,GLuint(draw));glGetIntegerv(GL_READ_BUFFER,&target_buffer);
            GLint target=0;glGetIntegerv(GL_DRAW_BUFFER0,&target);glReadBuffer(GLenum(target));glBindBuffer(GL_PIXEL_PACK_BUFFER,0);
            for(const auto field:fields)glPixelStorei(field,field==GL_PACK_ALIGNMENT?1:0);
        }
        ~ReadGuard(){
            glReadBuffer(GLenum(target_buffer));glBindFramebuffer(GL_READ_FRAMEBUFFER,GLuint(read_fbo));glReadBuffer(GLenum(read_buffer));
            glBindBuffer(GL_PIXEL_PACK_BUFFER,GLuint(pack_buffer));for(size_t i=0;i<fields.size();++i)glPixelStorei(fields[i],pack[i]);
        }
    };
public:
    struct Handles {GLuint buffer=0,vao=0,program=0;uint64_t gpu_bytes=0;};
    using ProbeOptions=CpuPageGpuProbe::Options;
    CpuPageReferenceRaster(const std::filesystem::path& oracle_manifest,const std::filesystem::path& output,
        std::function<void()> check_current,bool fail_after_reference_draw=false,ProbeOptions options={}):m_manifest_path(oracle_manifest),m_output(output),m_check(std::move(check_current)),
        m_deadline(Clock::now()+std::chrono::seconds(120)),m_fail_after_reference_draw(fail_after_reference_draw),m_probe_options(options) {
        require(m_check!=nullptr,"reference current-source checker absent");check();
        CpuPageGpuProbe::admit_new_reference();
        m_gl_context=CpuPageGpuProbeRetirement::current_context();
        require(output.is_absolute()&&output.u8string().size()<=4096&&!std::filesystem::exists(output),"reference output must be fresh and absolute");
        m_charge=std::make_unique<Charge>();
        m_manifest=read_json(oracle_manifest);
        const bool candidate=m_manifest.at("schema")=="gpu_fill_candidate_boundary_selector_f32_v1";
        require(m_manifest.at("candidate_members_consumed")==false&&m_manifest.at("float_source")=="production_selector_vertices"&&
            (candidate ? m_manifest.at("production_selector_oracle")==false&&m_manifest.at("candidate_boundary_consumed")==true&&
                m_manifest.at("independent_membership")==false : m_manifest.at("schema")=="gpu_fill_production_selector_boundary_f32_v1"&&
                m_manifest.at("production_selector_oracle")==true&&!m_manifest.value("candidate_boundary_consumed",false)),"reference oracle provenance");
        m_root_count=candidate?m_manifest.at("root_count").get<uint64_t>():8461756u;
        require(m_root_count>0&&m_root_count<UINT32_MAX,"reference source root count");
        m_tile=std::make_unique<uint8_t[]>(tile_bytes);m_compare=std::make_unique<uint8_t[]>(tile_bytes);
        try {
            load_geometry();require(std::filesystem::create_directory(output),"reference output creation");
            m_result={{"schema","gpu_fill_same_framebuffer_reference_v1"},{"complete",false},{"state","armed"},
            {"oracle_manifest_path",oracle_manifest.u8string()},{"independent_geometry",true},{"same_actual_framebuffer",true},
            {"candidate_boundary_consumed",candidate},{"independent_membership",!candidate},
            {"evidence_scope",candidate?"selector_endpoint_raster":"independent_selector_boundary_raster"},
            {"oracle_root_uv_fnv",m_manifest.at("root_uv_fnv")},{"oracle_float_fnv",m_manifest.at("float_fnv")},
            {"candidate_receipt_suppressed",false},{"reference_frame",false},{"cpu_reserved_bytes",cpu_reserve},
            {"cpu_hard_limit_bytes",16ull<<20},{"tile_capacity_bytes",tile_bytes},{"gpu_bytes",m_count*24u},
            {"gpu_hard_limit_bytes",gpu_limit},{"deadline_seconds",120},{"deadline_enforcement","cooperative; external owned-process watchdog"},
                {"fault_after_reference_draw",fail_after_reference_draw},{"candidate_performance_evidence",false},{"acceptance_complete",false}};
            if(options.capture_vertices||options.capture_samples)m_probe=std::make_unique<CpuPageGpuProbe>(output/"gpu-probe",[this]{check();},options,m_count*24u,m_count,
                std::filesystem::u8path(m_manifest.at("binary_path").get<std::string>()));
        }catch(...){m_probe.reset();release_gl();throw;}
    }
    ~CpuPageReferenceRaster(){m_probe.reset();release_gl();}
    CpuPageReferenceRaster(const CpuPageReferenceRaster&)=delete;
    CpuPageReferenceRaster& operator=(const CpuPageReferenceRaster&)=delete;
    Handles handles()const noexcept{return {m_vbo,m_vao,m_program,m_count*24u};}
    // Called immediately before the candidate GL_LINES. true means the helper
    // drew a reference and caller MUST suppress all candidate draw receipts.
    bool before_draw(const Json& identity) {
        bool suppress_candidate=false;
        try {
            // A second Painter invocation in the same scene frame must not
            // turn an already drawn (or failed) reference into a candidate.
            if(m_suppressed_frame&&identity.at("frame_serial").get<uint64_t>()==m_suppressed_frame)return true;
            if(m_stage==4||m_failed)return false;
            check();validate_identity(identity);
            if(m_stage==0) {
                m_identity=identity;m_actual_frame=identity.at("frame_serial").get<uint64_t>();
                m_identity.erase("frame_serial");m_state=state();capture("base");m_stage=1;
                m_result.update({{"state","actual_pending"},{"actual_frame",m_actual_frame},{"identity",m_identity},{"width",m_width},{"height",m_height}});
                if(m_probe){m_probe->capture_samples("actual_base",identity);m_probe->begin_vertices("actual",identity);}return false;
            }
            require(m_stage==2,"reference before/after hook order");
            auto comparable=identity;comparable.erase("frame_serial");require(comparable==m_identity,"reference identity changed between frames");
            m_reference_frame=identity.at("frame_serial").get<uint64_t>();require(m_reference_frame>m_actual_frame,"reference requires a later frame");
            require(state()==m_state,"reference raster state changed between frames");
            capture("reference_base");equal_files("base_rgba","reference_base_rgba");equal_files("base_depth","reference_base_depth");
            if(m_probe)m_probe->capture_samples("reference_base",identity);
            // From this point the frame belongs exclusively to the independent
            // reference, even if a GL/driver/allocation failure follows its draw.
            suppress_candidate=true;m_suppressed_frame=m_reference_frame;
            m_result.update({{"candidate_receipt_suppressed",true},{"reference_frame",true},{"suppressed_frame_serial",m_suppressed_frame}});
            draw_reference(identity);m_stage=3;m_result["state"]="reference_pending";return true;
        }catch(const std::exception& failure){fail(failure.what());return suppress_candidate;}
        catch(...){fail("unknown independent reference failure");return suppress_candidate;}
    }
    void after_draw(const Json& identity) {
        // A failed source check must never strand an active TF/query or permit
        // a later program switch while transform feedback is active.
        if(m_probe&&m_probe->tf_active())try{m_probe->end_vertices();}catch(const std::exception& failure){fail(failure.what());return;}
        if(m_stage==4||m_failed)return;
        try {
            check();validate_identity(identity);auto comparable=identity;comparable.erase("frame_serial");
            require(comparable==m_identity&&state()==m_state,"reference identity/state changed during draw");
            if(m_stage==1) {
                require(identity.at("frame_serial").get<uint64_t>()==m_actual_frame,"actual frame changed during draw");
                capture("actual");equal_files("base_depth","actual_depth");if(m_probe)m_probe->capture_samples("actual_after",identity);
                m_stage=2;m_result["state"]="await_reference";return;
            }
            require(m_stage==3&&identity.at("frame_serial").get<uint64_t>()==m_reference_frame,"reference after hook order");
            capture("reference");equal_files("base_depth","reference_depth");if(m_probe){m_probe->capture_samples("reference_after",identity);require(m_probe->observation().at("complete").get<bool>(),"GPU probe incomplete");}check();
            m_stage=4;m_result.update({{"complete",true},{"state","complete"},{"base_equal",true},{"depth_unchanged",true},
                {"state_equal",true},{"candidate_receipt_suppressed",true},{"reference_frame",true},{"actual_frame",m_actual_frame},
                {"reference_frame_serial",m_reference_frame},{"identity",m_identity},{"raster_state",m_state},
                {"width",m_width},{"height",m_height},{"files",m_files}});write_receipt();
        }catch(const std::exception& failure){fail(failure.what());}
    }
    Json observation()const{auto result=m_result;if(m_probe)result["gpu_probe"]=m_probe->observation();return result;}
private:
    static void require(bool yes,const char* why){if(!yes)throw std::runtime_error(why);}
    static void hash(const void* data,size_t size,uint64_t& value){const auto* p=static_cast<const uint8_t*>(data);for(size_t i=0;i<size;++i)value=(value^p[i])*1099511628211ull;}
    static void safe_file(const std::filesystem::path& p,uint64_t max){require(p.is_absolute()&&p.u8string().size()<=4096&&!std::filesystem::is_symlink(p)&&
        std::filesystem::is_regular_file(p)&&std::filesystem::file_size(p)<=max,"reference input path/bound");}
    static Json read_json(const std::filesystem::path& path){safe_file(path,8192);std::ifstream in(path,std::ios::binary);Json result;in>>result;require(bool(in),"reference manifest read");return result;}
    void check()const{
        m_check();require(Clock::now()<m_deadline,"reference 120s deadline");
        const auto stats=surface_paint_host_memory().stats();const auto budget=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),stats.used_bytes);
        require(budget.headroom_bytes>=(64ull<<20)&&stats.used_bytes<std::min(stats.limit_bytes,budget.limit_bytes),"reference low Host memory");
    }
    void release_gl()noexcept{CpuPageGpuProbe::retire_reference(m_vao,m_vbo,m_program,m_count*24u,m_gl_context);m_vao=m_vbo=m_program=0;}
    static GLuint shader(GLenum kind,const char* text){
        const auto s=glCreateShader(kind);require(s!=0,"reference shader allocation");glShaderSource(s,1,&text,nullptr);glCompileShader(s);
        GLint ok=0;glGetShaderiv(s,GL_COMPILE_STATUS,&ok);if(!ok){glDeleteShader(s);throw std::runtime_error("reference shader compile");}return s;
    }
    void load_geometry(){
        const auto binary=std::filesystem::u8path(m_manifest.at("binary_path").get<std::string>());
        const auto uv_path=std::filesystem::u8path(m_manifest.at("root_uv_path").get<std::string>());
        safe_file(binary,96u+72u*(gpu_limit/24u));safe_file(uv_path,256u*(gpu_limit/24u));
        std::ifstream in(binary,std::ios::binary),uv_stream(uv_path);std::array<uint64_t,12> h{};in.read(reinterpret_cast<char*>(h.data()),sizeof(h));
        require(bool(in)&&h[0]==magic&&h[1]==1&&h[2]==96&&h[3]==72&&h[11]==0,"reference binary header");
        m_count=h[4];require(m_count&&m_count<=gpu_limit/24u&&m_manifest.at("count").get<uint64_t>()==m_count&&
            std::filesystem::file_size(binary)==96u+72u*m_count,"reference geometry capacity/length");
        const auto& id=m_manifest.at("identity");const char* keys[]={"request","parameter_generation","source_mesh_revision","source_commit_revision"};
        for(size_t i=0;i<4;++i)require(h[5+i]==id.at(keys[i]).get<uint64_t>(),"reference binary source identity");
        DrawGuard guard;glGenBuffers(1,&m_vbo);glGenVertexArrays(1,&m_vao);require(m_vbo&&m_vao,"reference VBO/VAO allocation");
        glBindBuffer(GL_ARRAY_BUFFER,m_vbo);glBufferData(GL_ARRAY_BUFFER,GLsizeiptr(m_count*24u),nullptr,GL_STATIC_DRAW);
        require(glGetError()==GL_NO_ERROR,"reference VBO admission");
        uint64_t uv_hash=14695981039346656037ull,float_hash=uv_hash;std::array<float,6u*4096u> chunk{};size_t buffered=0;uint64_t uploaded=0;
        for(uint64_t row=0;row<m_count;++row){
            if((row&4095u)==0)check();std::array<int64_t,6> uv{};std::array<float,6> points{};
            in.read(reinterpret_cast<char*>(uv.data()),48);in.read(reinterpret_cast<char*>(points.data()),24);require(bool(in),"reference truncated record");
            std::array<char,1024> line{};uv_stream.getline(line.data(),std::streamsize(line.size()));
            require(bool(uv_stream)&&Json::parse(line.data()).get<std::array<int64_t,6>>()==uv,"reference binary/rootUV order");
            require(uv[0]>=0&&uint64_t(uv[0])<m_root_count&&(uv[5]==0xffffffffll||(uv[5]>=0&&uint64_t(uv[5])<m_root_count)),"reference root range");
            for(size_t i=1;i<5;++i)require(uv[i]>=0&&uv[i]<=(1ll<<31),"reference UV range");
            require(uv[1]+uv[2]<=(1ll<<31)&&uv[3]+uv[4]<=(1ll<<31)&&(uv[1]!=uv[3]||uv[2]!=uv[4]),"reference UV geometry");
            for(const auto p:points)require(std::isfinite(p),"reference float nonfinite");hash(uv.data(),48,uv_hash);hash(points.data(),24,float_hash);
            std::copy(points.begin(),points.end(),chunk.begin()+buffered*6u);++buffered;
            if(buffered==4096u||row+1u==m_count){glBufferSubData(GL_ARRAY_BUFFER,GLintptr(uploaded*24u),GLsizeiptr(buffered*24u),chunk.data());uploaded+=buffered;buffered=0;}
        }
        require(uv_stream.peek()==std::char_traits<char>::eof()&&uv_hash==h[9]&&float_hash==h[10]&&
            std::stoull(m_manifest.at("root_uv_fnv").get<std::string>(),nullptr,16)==uv_hash&&
            std::stoull(m_manifest.at("float_fnv").get<std::string>(),nullptr,16)==float_hash,"reference binary hashes/trailing UV");
        const char* vs=R"(#version 430
layout(location=0) in vec3 selector_position;
uniform mat4 view_model_matrix;uniform mat4 projection_matrix;uniform vec4 clip_plane;uniform bool clip_active;
out float clipped;
void main(){clipped=clip_active?dot(vec4(selector_position,1.),clip_plane):-1.;
gl_Position=projection_matrix*view_model_matrix*vec4(selector_position,1.);gl_Position.z-=0.00001*abs(gl_Position.w);})";
        const char* fs=R"(#version 430
in float clipped;out vec4 color;void main(){if(clipped>0.)discard;color=vec4(1.);})";
        GLuint vertex=0,fragment=0;
        try{vertex=shader(GL_VERTEX_SHADER,vs);fragment=shader(GL_FRAGMENT_SHADER,fs);m_program=glCreateProgram();require(m_program!=0,"reference program allocation");
            glAttachShader(m_program,vertex);glAttachShader(m_program,fragment);
            if(m_probe_options.capture_vertices){const char* outputs[]={"gl_Position","clipped"};glTransformFeedbackVaryings(m_program,2,outputs,GL_INTERLEAVED_ATTRIBS);}
            glLinkProgram(m_program);GLint ok=0;glGetProgramiv(m_program,GL_LINK_STATUS,&ok);require(ok!=0,"reference program link");}
        catch(...){if(vertex)glDeleteShader(vertex);if(fragment)glDeleteShader(fragment);throw;}
        glDeleteShader(vertex);glDeleteShader(fragment);glBindVertexArray(m_vao);glBindBuffer(GL_ARRAY_BUFFER,m_vbo);
        glEnableVertexAttribArray(0);glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,12,nullptr);require(glGetError()==GL_NO_ERROR,"reference geometry upload");
    }
    void validate_identity(const Json& identity){
        for(auto it=m_manifest.at("identity").begin();it!=m_manifest.at("identity").end();++it)
            require(identity.contains(it.key())&&identity.at(it.key())==it.value(),"reference current identity differs from oracle");
        for(const auto key:{"request","parameter_generation","source_mesh_revision","source_commit_revision","seed_key","material","angle_degrees","clip_active","clip_plane"})
            require(m_manifest.at("identity").contains(key),"reference oracle identity missing");
        for(const auto key:{"view_model","projection"}){require(identity.at(key).size()==16,"reference matrix dimension");for(const auto& p:identity.at(key))require(std::isfinite(p.get<float>()),"reference matrix nonfinite");}
        require(identity.at("clip_plane").size()==4&&identity.at("viewport").size()==4&&identity.at("frame_serial").get<uint64_t>()>0,"reference frame identity missing");
        for(const auto& p:identity.at("clip_plane"))require(std::isfinite(p.get<float>()),"reference plane nonfinite");
        const auto viewport=identity.at("viewport").get<std::array<int,4>>();
        require(viewport[0]==0&&viewport[1]==0&&viewport[2]>0&&viewport[3]>0&&viewport[2]<=8192&&viewport[3]<=8192,"reference viewport bound");
        m_width=viewport[2];m_height=viewport[3];
        GLint current=0;glGetIntegerv(GL_CURRENT_PROGRAM,&current);require(current!=0,"reference candidate program absent");
        for(const auto& pair:std::array<std::pair<const char*,const char*>,2>{{{"view_model","view_model_matrix"},{"projection","projection_matrix"}}}){
            const auto expected=identity.at(pair.first).get<std::array<float,16>>();std::array<float,16> actual{};
            const auto location=glGetUniformLocation(GLuint(current),pair.second);require(location>=0,"reference candidate matrix uniform absent");
            glGetUniformfv(GLuint(current),location,actual.data());require(std::memcmp(actual.data(),expected.data(),sizeof(actual))==0,"reference candidate matrix uniform differs");}
        const auto plane=identity.at("clip_plane").get<std::array<float,4>>();std::array<float,4> actual_plane{};
        const auto plane_location=glGetUniformLocation(GLuint(current),"clip_plane"),active_location=glGetUniformLocation(GLuint(current),"clip_active");
        require(plane_location>=0&&active_location>=0,"reference candidate clip uniforms absent");
        glGetUniformfv(GLuint(current),plane_location,actual_plane.data());GLint active=0;glGetUniformiv(GLuint(current),active_location,&active);
        require(std::memcmp(plane.data(),actual_plane.data(),sizeof(plane))==0&&bool(active)==identity.at("clip_active").get<bool>(),"reference candidate plane uniform differs");
    }
    Json state(){
        Json s;const GLenum ints[]={GL_DRAW_FRAMEBUFFER_BINDING,GL_DRAW_BUFFER0,GL_SAMPLES,GL_SAMPLE_BUFFERS,GL_DEPTH_FUNC,
            GL_BLEND_SRC_RGB,GL_BLEND_DST_RGB,GL_BLEND_SRC_ALPHA,GL_BLEND_DST_ALPHA,GL_BLEND_EQUATION_RGB,GL_BLEND_EQUATION_ALPHA,
            GL_STENCIL_FUNC,GL_STENCIL_REF,GL_STENCIL_VALUE_MASK,GL_STENCIL_FAIL,GL_STENCIL_PASS_DEPTH_FAIL,GL_STENCIL_PASS_DEPTH_PASS,
            GL_STENCIL_BACK_FUNC,GL_STENCIL_BACK_REF,GL_STENCIL_BACK_VALUE_MASK,GL_STENCIL_BACK_FAIL,GL_STENCIL_BACK_PASS_DEPTH_FAIL,GL_STENCIL_BACK_PASS_DEPTH_PASS,
            GL_CURRENT_PROGRAM,GL_VERTEX_ARRAY_BINDING,GL_LINE_SMOOTH_HINT,GL_PROVOKING_VERTEX,GL_LOGIC_OP_MODE};
        auto values=Json::array();for(const auto field:ints){GLint value=0;glGetIntegerv(field,&value);values.push_back(value);}s["integer_state"]=values;
        require(values.at(0)==0,"reference currently supports actual default framebuffer only");
        const GLenum caps[]={GL_BLEND,GL_DEPTH_TEST,GL_SCISSOR_TEST,GL_STENCIL_TEST,GL_DITHER,GL_MULTISAMPLE,GL_FRAMEBUFFER_SRGB,
            GL_LINE_SMOOTH,GL_RASTERIZER_DISCARD,GL_SAMPLE_ALPHA_TO_COVERAGE,GL_SAMPLE_ALPHA_TO_ONE,GL_SAMPLE_COVERAGE,GL_SAMPLE_MASK,GL_SAMPLE_SHADING,
            GL_COLOR_LOGIC_OP,GL_DEPTH_CLAMP};
        values=Json::array();for(const auto cap:caps)values.push_back(glIsEnabled(cap)==GL_TRUE);s["enabled"]=values;
        std::array<GLint,4> viewport{},scissor{};glGetIntegerv(GL_VIEWPORT,viewport.data());glGetIntegerv(GL_SCISSOR_BOX,scissor.data());
        require(viewport==std::array<int,4>{0,0,m_width,m_height},"reference actual viewport differs");s["viewport"]=viewport;s["scissor"]=scissor;
        std::array<GLboolean,4> color{};GLboolean depth=0,invert=0;glGetBooleanv(GL_COLOR_WRITEMASK,color.data());glGetBooleanv(GL_DEPTH_WRITEMASK,&depth);
        require(depth==GL_FALSE&&glIsEnabled(GL_DEPTH_TEST)==GL_TRUE,"reference requires candidate read-only depth test");
        s["color_write"]=color;s["depth_write"]=depth;glGetBooleanv(GL_SAMPLE_COVERAGE_INVERT,&invert);s["sample_invert"]=invert;
        GLfloat width=0,coverage=0,shading=0;glGetFloatv(GL_LINE_WIDTH,&width);glGetFloatv(GL_SAMPLE_COVERAGE_VALUE,&coverage);glGetFloatv(GL_MIN_SAMPLE_SHADING_VALUE,&shading);
        s["line_width"]=width;s["sample_coverage"]=coverage;s["min_sample_shading"]=shading;
        std::array<GLfloat,4> blend{};std::array<GLdouble,2> depthrange{};glGetFloatv(GL_BLEND_COLOR,blend.data());glGetDoublev(GL_DEPTH_RANGE,depthrange.data());s["blend_color"]=blend;s["depth_range"]=depthrange;
        GLint masks=0;glGetIntegerv(GL_MAX_SAMPLE_MASK_WORDS,&masks);require(masks>=0&&masks<=32,"reference sample mask bound");
        values=Json::array();for(GLuint i=0;i<GLuint(masks);++i){GLint mask=0;glGetIntegeri_v(GL_SAMPLE_MASK_VALUE,i,&mask);values.push_back(mask);}s["sample_masks"]=values;
        GLint program=0;glGetIntegerv(GL_CURRENT_PROGRAM,&program);values=Json::array();
        for(const auto name:{"view_model_matrix","projection_matrix","clip_plane"}){
            std::array<float,16> uniform{};glGetUniformfv(GLuint(program),glGetUniformLocation(GLuint(program),name),uniform.data());
            const size_t count=std::strcmp(name,"clip_plane")==0?4u:16u;for(size_t i=0;i<count;++i){uint32_t bits=0;std::memcpy(&bits,&uniform[i],4);values.push_back(bits);}}
        s["candidate_uniform_float_bits"]=values;values=Json::array();GLint clip_count=0;glGetIntegerv(GL_MAX_CLIP_DISTANCES,&clip_count);
        require(clip_count>=0&&clip_count<=32,"reference clip distance bound");
        for(GLint i=0;i<clip_count;++i){const bool enabled=glIsEnabled(GL_CLIP_DISTANCE0+i)==GL_TRUE;require(!enabled,"reference user clip distance unsupported");values.push_back(enabled);}s["clip_distances"]=values;
        values=Json::array();for(GLenum prop:{GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE,GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE,GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE,
            GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE,GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING,GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE}){
            GLint value=0;glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,GL_BACK_LEFT,prop,&value);values.push_back(value);}s["actual_color_format"]=values;
        GLint bits=0;glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,GL_DEPTH,GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE,&bits);s["actual_depth_bits"]=bits;
        require(glGetError()==GL_NO_ERROR,"reference raster state query");return s;
    }
    void draw_reference(const Json& id){
        DrawGuard guard;glUseProgram(m_program);glBindVertexArray(m_vao);
        const auto view=id.at("view_model").get<std::array<float,16>>(),projection=id.at("projection").get<std::array<float,16>>();
        const auto plane=id.at("clip_plane").get<std::array<float,4>>();
        glUniformMatrix4fv(glGetUniformLocation(m_program,"view_model_matrix"),1,GL_FALSE,view.data());
        glUniformMatrix4fv(glGetUniformLocation(m_program,"projection_matrix"),1,GL_FALSE,projection.data());
        glUniform4fv(glGetUniformLocation(m_program,"clip_plane"),1,plane.data());glUniform1i(glGetUniformLocation(m_program,"clip_active"),id.at("clip_active").get<bool>()?1:0);
        if(m_probe)m_probe->begin_vertices("reference",id);
        glDrawArrays(GL_LINES,0,GLsizei(m_count*2u));
        if(m_probe)m_probe->end_vertices();
        if(m_fail_after_reference_draw)throw std::runtime_error("injected failure after independent reference draw");
        require(glGetError()==GL_NO_ERROR,"independent reference draw");
    }
    void capture(const std::string& prefix){
        ReadGuard guard;const int rows=std::max(1,int(tile_bytes/(uint64_t(m_width)*4u)));
        for(const auto depth:{false,true}){
            const auto key=prefix+(depth?"_depth":"_rgba");const auto path=m_output/(key+".raw");
            require(!std::filesystem::exists(path),"reference capture must be fresh");std::ofstream out(path,std::ios::binary);
            for(int y=0;y<m_height;y+=rows){check();const int height=std::min(rows,m_height-y);const auto bytes=size_t(m_width)*height*4u;
                glReadPixels(0,y,m_width,height,depth?GL_DEPTH_COMPONENT:GL_RGBA,depth?GL_FLOAT:GL_UNSIGNED_BYTE,m_tile.get());
                require(glGetError()==GL_NO_ERROR,"reference actual framebuffer read");out.write(reinterpret_cast<const char*>(m_tile.get()),std::streamsize(bytes));}
            out.flush();require(bool(out),"reference capture write");m_files[key]=path.u8string();
        }
    }
    void equal_files(const char* first,const char* second){
        std::ifstream a(std::filesystem::u8path(m_files.at(first).get<std::string>()),std::ios::binary),b(std::filesystem::u8path(m_files.at(second).get<std::string>()),std::ios::binary);
        const uint64_t total=uint64_t(m_width)*m_height*4u;
        for(uint64_t offset=0;offset<total;offset+=tile_bytes){check();const auto bytes=std::streamsize(std::min(tile_bytes,total-offset));
            a.read(reinterpret_cast<char*>(m_tile.get()),bytes);b.read(reinterpret_cast<char*>(m_compare.get()),bytes);
            require(bool(a)&&bool(b)&&std::memcmp(m_tile.get(),m_compare.get(),size_t(bytes))==0,"reference base/depth bytes differ");}
    }
    void write_receipt(){std::ofstream out(m_output/"reference-raster.json",std::ios::binary);out<<observation().dump(2)<<'\n';out.flush();require(bool(out),"reference receipt write");}
    void fail(const std::string& why){m_failed=true;m_result["complete"]=false;m_result["state"]="failed";m_result["error"]=why;m_result["files"]=m_files;
        try{write_receipt();}catch(...){} }
    std::filesystem::path m_manifest_path,m_output;std::function<void()> m_check;Clock::time_point m_deadline;
    std::unique_ptr<Charge> m_charge;std::unique_ptr<uint8_t[]> m_tile,m_compare;
    GLuint m_vbo=0,m_vao=0,m_program=0;uint64_t m_count=0,m_root_count=0,m_actual_frame=0,m_reference_frame=0,m_suppressed_frame=0;int m_width=0,m_height=0,m_stage=0;
    bool m_failed=false,m_fail_after_reference_draw=false;
    ProbeOptions m_probe_options;std::unique_ptr<CpuPageGpuProbe> m_probe;
    uintptr_t m_gl_context=0;
    Json m_manifest,m_identity,m_state,m_files=Json::object(),m_result;
};
}
