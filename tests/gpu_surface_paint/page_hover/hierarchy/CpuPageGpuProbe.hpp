#pragma once
// Test-only, post-endpoint observations. Private MS textures are COPY sources
// for texelFetch only: no geometry is rasterized into a substitute framebuffer.
#include <glad/gl.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include "CpuPageGpuProbeRetirement.hpp"
#include "CpuPageGpuProbeTfLayout.hpp"
#include "CpuPageGpuProbeBufferRange.hpp"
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
#include <set>
#include <stdexcept>
#include <string>

namespace Slic3r::GUI::PageHoverTest::large_oracle {
// One fixed retirement owner outlives every probe in this test process/context.
// A failed drain retains BOTH names and payload debt; admission stays poisoned
// until a subsequent fence proves completion, or the owned context is destroyed.
struct CpuPageGpuProbeRetirement {
    enum class Kind:uint8_t{Buffer,Texture,Framebuffer,Program,Shader,VertexArray,TransformFeedback,Query};
    struct Name{Kind kind=Kind::Buffer;GLuint id=0;};
    std::array<Name,32> names{};CpuPageGpuProbeRetirementPolicy policy;GLsync fence=nullptr;uintptr_t context=0;
    static CpuPageGpuProbeRetirement& instance(){static CpuPageGpuProbeRetirement value;return value;}
    static uintptr_t current_context()noexcept{
#ifdef _WIN32
        return reinterpret_cast<uintptr_t>(wglGetCurrentContext());
#else
        // This diagnostic's acceptance host is Windows. No cross-context
        // retirement collection is inferred on an unsupported host.
        return 0;
#endif
    }
    static bool context_healthy()noexcept{return glGetString(GL_VERSION)!=nullptr&&(!glGetGraphicsResetStatus||glGetGraphicsResetStatus()==GL_NO_ERROR);}
    static bool drain()noexcept {
        if(!context_healthy())return false;auto sync=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);if(!sync)return false;glFlush();
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);bool done=false;
        do{const auto status=glClientWaitSync(sync,GL_SYNC_FLUSH_COMMANDS_BIT,1000000);
            if(status==GL_ALREADY_SIGNALED||status==GL_CONDITION_SATISFIED){done=context_healthy();break;}
            if(status==GL_WAIT_FAILED)break;
        }while(std::chrono::steady_clock::now()<deadline);glDeleteSync(sync);return done;
    }
    static bool erase(Name name)noexcept {
        const auto id=name.id;if(!id)return true;
        switch(name.kind){
        case Kind::Buffer:glDeleteBuffers(1,&id);return glIsBuffer(id)==GL_FALSE;
        case Kind::Texture:glDeleteTextures(1,&id);return glIsTexture(id)==GL_FALSE;
        case Kind::Framebuffer:glDeleteFramebuffers(1,&id);return glIsFramebuffer(id)==GL_FALSE;
        case Kind::Program:glDeleteProgram(id);return glIsProgram(id)==GL_FALSE;
        case Kind::Shader:glDeleteShader(id);return glIsShader(id)==GL_FALSE;
        case Kind::VertexArray:glDeleteVertexArrays(1,&id);return glIsVertexArray(id)==GL_FALSE;
        case Kind::TransformFeedback:glDeleteTransformFeedbacks(1,&id);return glIsTransformFeedback(id)==GL_FALSE;
        case Kind::Query:glDeleteQueries(1,&id);return glIsQuery(id)==GL_FALSE;
        }return false;
    }
    void adopt(const Name* incoming,size_t count,uint64_t bytes,uintptr_t source_context=0)noexcept {
        // At most one failed stage (five names) plus its reference (three names)
        // can arrive: every allocation/constructor checks this poison first.
        const auto first=policy.objects;
        if(!policy.adopt(uint32_t(count),bytes))return;
        for(size_t i=0;i<count;++i)names[first+i]=incoming[i];
        if(first==0)context=source_context?source_context:current_context();
        if(!context||context!=current_context())return;
        if(fence)glDeleteSync(fence);fence=context_healthy()?glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0):nullptr;if(fence)glFlush();
    }
    bool collect(bool known_drained=false)noexcept {
        if(policy.can_admit())return true;
        if(!policy.valid||!context||context!=current_context())return false;
        bool done=known_drained&&context_healthy();
        if(!done&&fence&&context_healthy()){const auto status=glClientWaitSync(fence,GL_SYNC_FLUSH_COMMANDS_BIT,0);done=(status==GL_ALREADY_SIGNALED||status==GL_CONDITION_SATISFIED)&&context_healthy();}
        if(!done)return false;
        bool deleted=true;for(uint32_t i=0;i<policy.objects;++i){const bool erased=erase(names[i]);if(erased)names[i].id=0;deleted&=erased;}
        if(!deleted){policy.valid=false;return false;} // Never retry a possibly reused deleted name.
        if(!policy.finish(true,deleted))return false;
        names={};if(fence)glDeleteSync(fence);fence=nullptr;context=0;return true;
    }
    nlohmann::json observation()const{return {{"pending_bytes",policy.bytes},{"pending_objects",policy.objects},{"admission_blocked",!policy.can_admit()},{"context",context},
        {"valid",policy.valid},{"scope","fixed context/process owner; producer destruction never clears debt"}};}
};
struct CpuPageGpuProbeOptions {
    bool capture_vertices=false,capture_samples=false;
    std::array<int,4> roi_gl{688,296,288,128};
};
class CpuPageGpuProbe final {
    using Json=nlohmann::json;using Clock=std::chrono::steady_clock;
    static constexpr uint64_t limit=32ull<<20,cpu_bytes=8ull<<20,block_bytes=1ull<<20;
    struct Charge {
        template<class F>static void independent(F&& f){auto*& p=surface_paint_host_memory_scope();auto* old=p;p=nullptr;try{f();p=old;}catch(...){p=old;throw;}}
        Charge(){independent([]{surface_paint_host_memory().acquire(cpu_bytes,SurfacePaintHostMemoryKind::Scratch);});}
        ~Charge(){independent([]{surface_paint_host_memory().release(cpu_bytes,SurfacePaintHostMemoryKind::Scratch);});}
    };
    struct State {
        GLint draw=0,read=0,read_buffer=0,default_read=0,program=0,active=0,texture=0,storage=0,copy=0;
        GLint indexed=0;GLint64 start=0,size=0;GLboolean scissor=GL_FALSE;bool restored=false;
        State(){
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read);
            glGetIntegerv(GL_READ_BUFFER,&read_buffer);glBindFramebuffer(GL_READ_FRAMEBUFFER,0);glGetIntegerv(GL_READ_BUFFER,&default_read);
            glBindFramebuffer(GL_READ_FRAMEBUFFER,GLuint(read));glGetIntegerv(GL_CURRENT_PROGRAM,&program);glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
            glActiveTexture(GL_TEXTURE0);glGetIntegerv(GL_TEXTURE_BINDING_2D_MULTISAMPLE,&texture);glActiveTexture(GLenum(active));
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING,&storage);glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&copy);
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,0,&indexed);glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START,0,&start);glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE,0,&size);
            scissor=glIsEnabled(GL_SCISSOR_TEST);
        }
        void restore()noexcept{if(restored)return;restored=true;
            glUseProgram(GLuint(program));glBindFramebuffer(GL_READ_FRAMEBUFFER,0);glReadBuffer(GLenum(default_read));
            glBindFramebuffer(GL_READ_FRAMEBUFFER,GLuint(read));glReadBuffer(GLenum(read_buffer));glBindFramebuffer(GL_DRAW_FRAMEBUFFER,GLuint(draw));
            glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D_MULTISAMPLE,GLuint(texture));glActiveTexture(GLenum(active));
            if(indexed&&size>0)glBindBufferRange(GL_SHADER_STORAGE_BUFFER,0,GLuint(indexed),GLintptr(start),GLsizeiptr(size));else glBindBufferBase(GL_SHADER_STORAGE_BUFFER,0,GLuint(indexed));
            glBindBuffer(GL_SHADER_STORAGE_BUFFER,GLuint(storage));glBindBuffer(GL_COPY_READ_BUFFER,GLuint(copy));
            if(scissor)glEnable(GL_SCISSOR_TEST);else glDisable(GL_SCISSOR_TEST);
        }
        ~State(){restore();}
    };
    struct Objects {
        CpuPageGpuProbe& owner;State state;GLuint program=0,shader=0,texture=0,fbo=0,ssbo=0;uint64_t bytes=0;
        explicit Objects(CpuPageGpuProbe& p):owner(p){}
        ~Objects(){
            const bool drained=owner.drain_noexcept();state.restore();
            if(!drained){using R=CpuPageGpuProbeRetirement;std::array<R::Name,5> names{};size_t count=0;
                if(fbo)names[count++]={R::Kind::Framebuffer,fbo};if(texture)names[count++]={R::Kind::Texture,texture};if(ssbo)names[count++]={R::Kind::Buffer,ssbo};
                if(program)names[count++]={R::Kind::Program,program};if(shader)names[count++]={R::Kind::Shader,shader};
                R::instance().adopt(names.data(),count,bytes);owner.m_drained=false;return;}
            if(fbo){glDeleteFramebuffers(1,&fbo);owner.deleted(glIsFramebuffer(fbo)==GL_FALSE);}
            if(texture){glDeleteTextures(1,&texture);owner.deleted(glIsTexture(texture)==GL_FALSE);}
            if(ssbo){glDeleteBuffers(1,&ssbo);owner.deleted(glIsBuffer(ssbo)==GL_FALSE);}
            if(program){glDeleteProgram(program);owner.deleted(glIsProgram(program)==GL_FALSE);}
            if(shader){glDeleteShader(shader);owner.deleted(glIsShader(shader)==GL_FALSE);}
            owner.m_drained&=drained;if(drained)owner.release(bytes);
        }
    };
public:
    using Options=CpuPageGpuProbeOptions;
    static void admit_new_reference(){auto& retired=CpuPageGpuProbeRetirement::instance();demand(retired.collect(),"probe prior GPU retirement blocks rearm");}
    static void retire_reference(GLuint vao,GLuint buffer,GLuint program,uint64_t bytes,uintptr_t source_context)noexcept {
        using R=CpuPageGpuProbeRetirement;std::array<R::Name,3> names{};size_t count=0;
        if(vao)names[count++]={R::Kind::VertexArray,vao};if(buffer)names[count++]={R::Kind::Buffer,buffer};if(program)names[count++]={R::Kind::Program,program};
        if(!count)return;const bool drained=source_context==R::current_context()&&R::drain();auto& retired=R::instance();
        if(drained){retired.collect(true);for(size_t i=0;i<count;++i)R::erase(names[i]);}
        else retired.adopt(names.data(),count,buffer?bytes:0u,source_context);
    }
    static Json retirement_observation(){return CpuPageGpuProbeRetirement::instance().observation();}
    CpuPageGpuProbe(const std::filesystem::path& output,std::function<void()> check,Options options,
                    uint64_t reference_bytes,uint64_t lines,const std::filesystem::path& reference_binary)
        :m_output(output),m_check(std::move(check)),m_options(options),m_reference_bytes(reference_bytes),m_live(reference_bytes),m_peak(reference_bytes),m_lines(lines),m_reference_binary(reference_binary) {
        demand(reference_bytes<=limit&&lines>0&&lines<=(limit/40u),"probe reference/TF capacity");
        checkpoint();demand(output.is_absolute()&&!std::filesystem::exists(output)&&std::filesystem::create_directory(output),"probe output must be fresh");
        m_charge=std::make_unique<Charge>();m_block=std::make_unique<uint8_t[]>(block_bytes);
        m_draws=Json::object();m_stages=Json::object();
    }
    ~CpuPageGpuProbe(){abort_tf();}
    CpuPageGpuProbe(const CpuPageGpuProbe&)=delete;CpuPageGpuProbe& operator=(const CpuPageGpuProbe&)=delete;
    static constexpr uint64_t full_ms_bytes(int width,int height,int samples){return uint64_t(width)*uint64_t(height)*uint64_t(samples)*4u;}
    static constexpr bool valid_roi(int width,int height,const std::array<int,4>& roi){
        return width>0&&height>0&&width<=8192&&height<=8192&&roi[0]>=0&&roi[1]>=0&&roi[2]>0&&roi[3]>0&&
            int64_t(roi[0])+roi[2]<=width&&int64_t(roi[1])+roi[3]<=height&&uint64_t(roi[2])*4u*16u<=block_bytes;
    }
    bool tf_active()const noexcept{return m_tf_active||m_query_active;}
    void begin_vertices(const char* kind,const Json& identity){
        demand(!tf_active()&&!m_tf_buffer,"probe TF already active");checkpoint();m_tf_kind=kind;m_tf_identity=identity;
        const auto viewport=identity.at("viewport").get<std::array<int,4>>();m_width=viewport[2];m_height=viewport[3];
        demand(viewport[0]==0&&viewport[1]==0&&valid_roi(m_width,m_height,m_options.roi_gl),"probe TF ROI/full extent");
        try {
            GLint active=0,paused=0,current_query=0;glGetIntegerv(GL_TRANSFORM_FEEDBACK_ACTIVE,&active);glGetIntegerv(GL_TRANSFORM_FEEDBACK_PAUSED,&paused);
            glGetQueryiv(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN,GL_CURRENT_QUERY,&current_query);demand(!active&&!paused&&!current_query,"probe requires idle TF/query");
            glGetIntegerv(GL_CURRENT_PROGRAM,&m_tf_program);glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&m_tf_vao);
            if(m_options.capture_vertices){m_last_tf_reflection=query_tf_program(GLuint(m_tf_program));
                if(!cpu_page_gpu_probe_tf_layout_matches(m_last_tf_reflection,GLuint(m_tf_program)))
                    throw std::runtime_error("probe TF byte layout mismatch "+m_last_tf_reflection.dump());}
            else {GLint varyings=0;glGetProgramiv(GLuint(m_tf_program),GL_TRANSFORM_FEEDBACK_VARYINGS,&varyings);demand(varyings==0,"probe TF-off program unexpectedly configured for TF");}
            auto metadata=draw_identity(identity);metadata["tf_capture"]=m_options.capture_vertices;
            if(m_options.capture_vertices)metadata["tf_reflection"]=m_last_tf_reflection;
            glGetIntegerv(GL_TRANSFORM_FEEDBACK_BINDING,&m_old_tf);glGetIntegerv(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING,&m_old_tf_generic);
            if(m_tf_kind=="actual")export_draw_edges(metadata);
            else {
                metadata["reference_binary_path"]=m_reference_binary.u8string();GLint buffer=0,enabled=0,size=0,type=0,stride=0;void* pointer=nullptr;
                glGetVertexAttribiv(0,GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING,&buffer);glGetVertexAttribiv(0,GL_VERTEX_ATTRIB_ARRAY_ENABLED,&enabled);
                glGetVertexAttribiv(0,GL_VERTEX_ATTRIB_ARRAY_SIZE,&size);glGetVertexAttribiv(0,GL_VERTEX_ATTRIB_ARRAY_TYPE,&type);glGetVertexAttribiv(0,GL_VERTEX_ATTRIB_ARRAY_STRIDE,&stride);
                glGetVertexAttribPointerv(0,GL_VERTEX_ATTRIB_ARRAY_POINTER,&pointer);
                demand(buffer>0&&enabled&&size==3&&type==GL_FLOAT&&stride==12&&pointer==nullptr,"probe reference vertex binding mismatch");
                metadata["vertex_attrib0"]={{"buffer",buffer},{"enabled",enabled},{"size",size},{"type",type},{"stride",stride},{"offset",0}};
                metadata["tf_index_mapping"]="line i = independent float binary row i; vertex 2i/2i+1";
            }
            if(!m_options.capture_vertices){metadata.update({{"complete",true},{"lines",m_lines},{"vertices",m_lines*2u}});m_draws[m_tf_kind]=metadata;
                if(m_tf_kind=="actual")export_roi_sources({},metadata);return;}
            m_tf_metadata=std::move(metadata);acquire(m_lines*40u);m_tf_bytes=m_lines*40u;
            glGenBuffers(1,&m_tf_buffer);if(m_tf_buffer)created();glGenTransformFeedbacks(1,&m_tf_object);if(m_tf_object)created();glGenQueries(1,&m_tf_query);if(m_tf_query)created();
            demand(m_tf_buffer&&m_tf_object&&m_tf_query,"probe TF objects");glBindTransformFeedback(GL_TRANSFORM_FEEDBACK,m_tf_object);
            glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER,m_tf_buffer);glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER,GLsizeiptr(m_tf_bytes),nullptr,GL_STREAM_READ);
            glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER,0,m_tf_buffer);demand(glGetError()==GL_NO_ERROR,"probe TF storage");
            glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN,m_tf_query);m_query_active=true;
            glBeginTransformFeedback(GL_LINES);m_tf_active=true;demand(glGetError()==GL_NO_ERROR,"probe TF begin");
        }catch(...){m_error="probe begin TF failed";abort_tf();throw;}
    }
    // End BEFORE any source check, program switch or additional diagnostic work.
    void end_vertices(){
        if(!m_tf_buffer)return;
        try {
            end_tf_commands();wait_gpu();GLuint64 written=0;glGetQueryObjectui64v(m_tf_query,GL_QUERY_RESULT,&written);
            demand(written==m_lines,"probe TF primitive count mismatch");
            const auto path=m_output/(m_tf_kind+"-post-vs.f32");std::ofstream out(path,std::ios::binary);demand(bool(out),"probe TF output open");
            GLint old_copy=0;glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&old_copy);glBindBuffer(GL_COPY_READ_BUFFER,m_tf_buffer);
            try {for(uint64_t off=0;off<m_tf_bytes;off+=block_bytes){checkpoint();const auto n=std::min(block_bytes,m_tf_bytes-off);
                glGetBufferSubData(GL_COPY_READ_BUFFER,GLintptr(off),GLsizeiptr(n),m_block.get());demand(glGetError()==GL_NO_ERROR,"probe TF read");out.write(reinterpret_cast<const char*>(m_block.get()),std::streamsize(n));}
            }catch(...){glBindBuffer(GL_COPY_READ_BUFFER,GLuint(old_copy));throw;}
            glBindBuffer(GL_COPY_READ_BUFFER,GLuint(old_copy));out.flush();demand(bool(out),"probe TF write");
            m_tf_metadata.update({{"complete",true},{"lines",m_lines},{"vertices",m_lines*2u},{"primitives_written",written},
                {"tf_path",path.u8string()},{"tf_bytes",m_tf_bytes},{"tf_stride_bytes",20}});
            m_draws[m_tf_kind]=m_tf_metadata;
            if(m_tf_kind=="actual")export_roi_sources(path,m_tf_metadata);
            abort_tf();checkpoint();
        }catch(...){m_error="probe end TF failed";abort_tf();throw;}
    }
    void capture_samples(const char* stage,const Json& identity){
        if(!m_options.capture_samples)return;demand(!tf_active(),"probe sample capture during TF");checkpoint();
        try {
            const auto format=source_format(identity);Json evidence=format;evidence["identity"]=identity;evidence["complete"]=false;
            // Each aspect owns its own full-extent texture and drains/deletes it
            // before the other aspect can be allocated. Never hold both MS images.
            for(const bool depth:{true,false}){
                capture_aspect(stage,depth,identity,format,evidence);checkpoint();
            }
            evidence["complete"]=true;m_stages[stage]=std::move(evidence);
        }catch(...){m_error=std::string("probe sample stage failed: ")+stage;throw;}
    }
    Json observation()const{
        bool complete=m_error.empty()&&m_drained&&m_deleted_ok&&m_live==m_reference_bytes&&CpuPageGpuProbeRetirement::instance().policy.can_admit();
        complete&=m_draws.contains("actual")&&m_draws.contains("reference");
        if(m_options.capture_samples)for(const auto name:{"actual_base","actual_after","reference_base","reference_after"})complete&=m_stages.contains(name);
        return {{"schema","gpu_fill_vertex_sample_probe_v1"},{"complete",complete},{"error",m_error},{"directory",m_output.u8string()},
            {"capture_vertices",m_options.capture_vertices},{"capture_samples",m_options.capture_samples},
            {"link_observation",m_options.capture_vertices?"instrumented_initial_link_not_prior_binary":"original_link_without_tf_configuration"},
            {"candidate_performance_evidence",false},{"correctness_qualified",false},{"acceptance_complete",false},
            {"width",m_width},{"height",m_height},{"samples",4},{"roi_gl",m_options.roi_gl},
            {"gpu_limit_bytes",limit},{"gpu_peak_bytes",m_peak},{"gpu_live_bytes",m_live},{"retained_reference_bytes",m_reference_bytes},
            {"cpu_additional_reservation_bytes",cpu_bytes},{"cpu_joint_reservation_bytes",16ull<<20},
            {"tf_varyings",m_options.capture_vertices?Json({"gl_Position","clipped"}):Json::array()},{"tf_stride_bytes",m_options.capture_vertices?20:0},
            {"all_transient_objects_deleted",m_deleted_ok&&m_created==m_deleted&&m_drained&&m_live==m_reference_bytes},
            {"created_objects",m_created},{"deleted_objects",m_deleted},{"gpu_drained",m_drained},{"draws",m_draws},{"stages",m_stages},
            {"last_tf_reflection",m_last_tf_reflection},{"last_draw_identity",m_last_draw_identity},{"retirement",retirement_observation()},{"coverage_semantics","sample_color_changed_mask is observed color-write effect; not pre-depth primitive coverage"}};
    }
private:
    static void demand(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
    void checkpoint()const{
        demand(CpuPageGpuProbeRetirement::instance().policy.can_admit(),"probe undrained GPU debt blocks work");
        m_check();const auto stats=surface_paint_host_memory().stats();const auto policy=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),stats.used_bytes);
        demand(policy.headroom_bytes>=(64ull<<20)&&stats.used_bytes<std::min(stats.limit_bytes,policy.limit_bytes),"probe low Host memory");
    }
    void acquire(uint64_t bytes){demand(CpuPageGpuProbeRetirement::instance().policy.can_admit(),"probe pending GPU retirement blocks allocation");demand(bytes<=limit&&m_live<=limit-bytes,"probe joint 32MiB GPU admission");m_live+=bytes;m_peak=std::max(m_peak,m_live);}
    void release(uint64_t bytes)noexcept{if(bytes<=m_live-m_reference_bytes)m_live-=bytes;else m_deleted_ok=false;}
    void created()noexcept{++m_created;}
    void deleted(bool yes)noexcept{++m_deleted;m_deleted_ok&=yes;}
    void wait_gpu(){
        GLsync fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);demand(fence!=nullptr,"probe completion fence");glFlush();
        const auto deadline=Clock::now()+std::chrono::seconds(5);
        for(;;){const auto status=glClientWaitSync(fence,GL_SYNC_FLUSH_COMMANDS_BIT,1000000);
            if(status==GL_ALREADY_SIGNALED||status==GL_CONDITION_SATISFIED){glDeleteSync(fence);return;}
            if(status==GL_WAIT_FAILED||Clock::now()>=deadline){glDeleteSync(fence);throw std::runtime_error("probe GPU drain failed");}}
    }
    bool drain_noexcept()noexcept{return CpuPageGpuProbeRetirement::drain();}
    static Json bits(const float* values,size_t count){Json result=Json::array();for(size_t i=0;i<count;++i){uint32_t v=0;std::memcpy(&v,values+i,4);result.push_back(v);}return result;}
    Json draw_identity(const Json& identity){
        GLint p=0,v=0;glGetIntegerv(GL_CURRENT_PROGRAM,&p);glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&v);
        Json result={{"identity",identity},{"program",p},{"vao",v},{"ssbo",Json::array()},{"uniform_bits",Json::object()}};
        for(const auto name:{"view_model_matrix","projection_matrix","clip_plane"}){
            const auto location=glGetUniformLocation(GLuint(p),name);demand(location>=0,"probe actual uniform absent");std::array<float,16> value{};
            glGetUniformfv(GLuint(p),location,value.data());result["uniform_bits"][name]=bits(value.data(),std::strcmp(name,"clip_plane")==0?4u:16u);
        }
        GLint clip=0;glGetUniformiv(GLuint(p),glGetUniformLocation(GLuint(p),"clip_active"),&clip);result["clip_active"]=clip!=0;
        bool all_valid=true;
        for(GLuint binding:{2u,5u,6u}){GLint buffer=0,old_copy=0;GLint64 start=0,size=0,storage=0;const auto before=glGetError();
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,binding,&buffer);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START,binding,&start);glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE,binding,&size);
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&old_copy);
            if(buffer>0){glBindBuffer(GL_COPY_READ_BUFFER,GLuint(buffer));glGetBufferParameteri64v(GL_COPY_READ_BUFFER,GL_BUFFER_SIZE,&storage);}
            glBindBuffer(GL_COPY_READ_BUFFER,GLuint(old_copy));const auto error=glGetError();int64_t effective=0;
            const bool valid=before==GL_NO_ERROR&&error==GL_NO_ERROR&&cpu_page_gpu_probe_buffer_range(buffer,start,size,storage,effective);all_valid&=valid;
            result["ssbo"].push_back({{"binding",binding},{"buffer",buffer},{"raw_indexed_start",start},{"raw_indexed_size",size},{"storage_bytes",storage},
                {"start",start},{"size",effective},{"size_source",size==0?"base_zero_sentinel":"indexed_query"},{"error_before",before},{"query_error",error},{"valid",valid}});}
        m_last_draw_identity=result;demand(all_valid,"probe actual draw binding range/storage query");return result;
    }
    static Json query_tf_program(GLuint program){
        const auto before=glGetError();GLint current=0,count=0,mode=0,linked=0,max_name=0;
        glGetIntegerv(GL_CURRENT_PROGRAM,&current);glGetProgramiv(program,GL_LINK_STATUS,&linked);glGetProgramiv(program,GL_TRANSFORM_FEEDBACK_VARYINGS,&count);
        glGetProgramiv(program,GL_TRANSFORM_FEEDBACK_BUFFER_MODE,&mode);glGetProgramiv(program,GL_TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH,&max_name);
        const bool supported=GLAD_GL_VERSION_4_4&&glGetProgramInterfaceiv&&glGetProgramResourceiv&&glGetProgramResourceName;
        Json result={{"schema","gpu_contour_tf_layout_v1"},{"program",program},{"current_program",current},{"linked",linked},{"count",count},{"mode",mode},
            {"max_name_length",max_name},{"error_before",before},{"query_error",glGetError()},{"layout_query_supported",supported},
            {"legacy",Json::array()},{"varyings",Json::array()},{"buffers",Json::array()},{"varying_resource_count",0},{"buffer_resource_count",0}};
        for(GLuint i=0;i<GLuint(std::max(0,std::min(count,8)));++i){std::array<char,128> name{};GLsizei length=0;GLint size=0;GLenum type=0;
            glGetTransformFeedbackVarying(program,i,GLsizei(name.size()),&length,&size,&type,name.data());
            result["legacy"].push_back({{"index",i},{"name",name.data()},{"length",length},{"size",size},{"type",type},{"error",glGetError()}});}
        if(!supported)return result;
        GLint varyings=0,buffers=0;glGetProgramInterfaceiv(program,GL_TRANSFORM_FEEDBACK_VARYING,GL_ACTIVE_RESOURCES,&varyings);
        glGetProgramInterfaceiv(program,GL_TRANSFORM_FEEDBACK_BUFFER,GL_ACTIVE_RESOURCES,&buffers);const auto interface_error=glGetError();
        if(interface_error)result["query_error"]=interface_error;result["varying_resource_count"]=varyings;result["buffer_resource_count"]=buffers;
        const GLenum fields[]={GL_TYPE,GL_ARRAY_SIZE,GL_OFFSET,GL_TRANSFORM_FEEDBACK_BUFFER_INDEX};
        for(GLuint i=0;i<GLuint(std::max(0,std::min(varyings,8)));++i){std::array<GLint,4> values{};std::array<char,128> name{};GLsizei length=0;
            glGetProgramResourceiv(program,GL_TRANSFORM_FEEDBACK_VARYING,i,4,fields,4,nullptr,values.data());const auto value_error=glGetError();
            glGetProgramResourceName(program,GL_TRANSFORM_FEEDBACK_VARYING,i,GLsizei(name.size()),&length,name.data());const auto name_error=glGetError();
            result["varyings"].push_back({{"index",i},{"name",name.data()},{"name_length",length},{"type",values[0]},{"array_size",values[1]},
                {"offset",values[2]},{"buffer_index",values[3]},{"error",value_error?value_error:name_error}});}
        const GLenum buffer_fields[]={GL_BUFFER_BINDING,GL_TRANSFORM_FEEDBACK_BUFFER_STRIDE,GL_NUM_ACTIVE_VARIABLES};
        for(GLuint i=0;i<GLuint(std::max(0,std::min(buffers,8)));++i){std::array<GLint,3> values{};
            glGetProgramResourceiv(program,GL_TRANSFORM_FEEDBACK_BUFFER,i,3,buffer_fields,3,nullptr,values.data());
            result["buffers"].push_back({{"index",i},{"binding",values[0]},{"stride",values[1]},{"active_variables",values[2]},{"error",glGetError()}});}
        return result;
    }
    void export_draw_edges(Json& metadata){
        const auto& edge=metadata.at("ssbo").at(0);demand(edge.at("buffer").get<GLint>()>0&&edge.at("start").get<GLint64>()>=0&&
            edge.at("size").get<uint64_t>()==m_lines*32u,"probe actual DrawEdge count/binding mismatch");
        GLint old=0;glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&old);glBindBuffer(GL_COPY_READ_BUFFER,edge.at("buffer").get<GLuint>());
        const auto path=m_output/"actual-draw-edges.u32";std::ofstream out(path,std::ios::binary);
        try{for(uint64_t off=0;off<m_lines*32u;off+=block_bytes){checkpoint();const auto n=std::min(block_bytes,m_lines*32u-off);
            glGetBufferSubData(GL_COPY_READ_BUFFER,GLintptr(edge.at("start").get<uint64_t>()+off),GLsizeiptr(n),m_block.get());demand(glGetError()==GL_NO_ERROR,"probe DrawEdge read");
            out.write(reinterpret_cast<const char*>(m_block.get()),std::streamsize(n));}out.flush();demand(bool(out),"probe DrawEdge export");}
        catch(...){glBindBuffer(GL_COPY_READ_BUFFER,GLuint(old));throw;}glBindBuffer(GL_COPY_READ_BUFFER,GLuint(old));
        metadata["draw_edges_path"]=path.u8string();metadata["draw_edge_stride_bytes"]=32;metadata["tf_index_mapping"]="line i = DrawEdge record i; vertex 2i/2i+1";
    }
    void end_tf_commands()noexcept{
        if(m_tf_active){glEndTransformFeedback();m_tf_active=false;}if(m_query_active){glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);m_query_active=false;}
        glBindTransformFeedback(GL_TRANSFORM_FEEDBACK,GLuint(m_old_tf));glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER,GLuint(m_old_tf_generic));
    }
    void abort_tf()noexcept{
        if(!m_tf_buffer&&!m_tf_object&&!m_tf_query&&!m_tf_bytes)return;end_tf_commands();const bool drained=drain_noexcept();m_drained&=drained;
        if(!drained){using R=CpuPageGpuProbeRetirement;std::array<R::Name,3> names{};size_t count=0;
            if(m_tf_object)names[count++]={R::Kind::TransformFeedback,m_tf_object};if(m_tf_query)names[count++]={R::Kind::Query,m_tf_query};if(m_tf_buffer)names[count++]={R::Kind::Buffer,m_tf_buffer};
            R::instance().adopt(names.data(),count,m_tf_bytes);m_tf_buffer=m_tf_object=m_tf_query=0;m_tf_bytes=0;return;}
        if(m_tf_object){glDeleteTransformFeedbacks(1,&m_tf_object);deleted(glIsTransformFeedback(m_tf_object)==GL_FALSE);}
        if(m_tf_query){glDeleteQueries(1,&m_tf_query);deleted(glIsQuery(m_tf_query)==GL_FALSE);}
        if(m_tf_buffer){glDeleteBuffers(1,&m_tf_buffer);deleted(glIsBuffer(m_tf_buffer)==GL_FALSE);}
        m_tf_buffer=m_tf_object=m_tf_query=0;if(drained)release(m_tf_bytes);m_tf_bytes=0;
    }
    Json source_format(const Json& identity){
        const auto viewport=identity.at("viewport").get<std::array<int,4>>();m_width=viewport[2];m_height=viewport[3];const auto& roi=m_options.roi_gl;
        demand(viewport[0]==0&&viewport[1]==0&&valid_roi(m_width,m_height,roi),"probe ROI/full extent");
        GLint framebuffer=0,samples=0,buffers=0,draw=0;glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&framebuffer);glGetIntegerv(GL_SAMPLES,&samples);glGetIntegerv(GL_SAMPLE_BUFFERS,&buffers);glGetIntegerv(GL_DRAW_BUFFER0,&draw);
        demand(framebuffer==0&&samples==4&&buffers==1&&draw==GL_BACK&&glIsEnabled(GL_MULTISAMPLE),"probe requires actual default backbuffer MSAA4");
        const GLenum fields[]={GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE,GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE,GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE,GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE};
        for(const auto field:fields){GLint bits=0;glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,GL_BACK_LEFT,field,&bits);demand(bits==8,"probe RGBA8 format required");}
        GLint encoding=0,type=0,depth=0,stencil=0;glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,GL_BACK_LEFT,GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING,&encoding);
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,GL_BACK_LEFT,GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE,&type);
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,GL_DEPTH,GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE,&depth);glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,GL_STENCIL,GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE,&stencil);
        demand(encoding==GL_LINEAR&&type==GL_UNSIGNED_NORMALIZED&&depth==24&&stencil==8&&glGetError()==GL_NO_ERROR,"probe unsupported default color/depth/stencil format");
        return {{"framebuffer",0},{"width",m_width},{"height",m_height},{"samples",4},{"roi_gl",roi},
            {"color_internal_format","RGBA8"},{"depth_internal_format","DEPTH24_STENCIL8"},{"default_stencil_bits",stencil},
            {"sample_storage","copied_equal_samples_no_resolve"},{"private_rasterized",false},{"private_full_extent",true},
            {"copy_rect_semantics","same absolute source/destination XY; no translation or scale"},{"words_per_sample",4},
            {"depth_encoding","sampled_normalized_f32_bits_x; other words zero; not raw depth24 integer"},
            {"color_encoding","sampled_unorm8_f32_bits_rgba"}};
    }
    void capture_aspect(const char* stage,bool depth,const Json&,const Json&,Json& evidence){
        Objects objects(*this);const auto& roi=m_options.roi_gl;const int rows=std::min(32,int(block_bytes/(uint64_t(roi[2])*4u*16u)));
        const uint64_t texture_bytes=full_ms_bytes(m_width,m_height,4),ssbo_bytes=uint64_t(roi[2])*rows*4u*16u;
        acquire(texture_bytes+ssbo_bytes);objects.bytes=texture_bytes+ssbo_bytes;
        glGenTextures(1,&objects.texture);if(objects.texture)created();glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D_MULTISAMPLE,objects.texture);
        glTexStorage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE,4,depth?GL_DEPTH24_STENCIL8:GL_RGBA8,m_width,m_height,GL_TRUE);
        GLint samples=0,width=0,height=0,fixed=0,format=0;glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE,0,GL_TEXTURE_SAMPLES,&samples);glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE,0,GL_TEXTURE_WIDTH,&width);glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE,0,GL_TEXTURE_HEIGHT,&height);
        glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE,0,GL_TEXTURE_FIXED_SAMPLE_LOCATIONS,&fixed);glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE,0,GL_TEXTURE_INTERNAL_FORMAT,&format);
        demand(objects.texture&&samples==4&&width==m_width&&height==m_height&&fixed==GL_TRUE&&format==GLint(depth?GL_DEPTH24_STENCIL8:GL_RGBA8)&&glGetError()==GL_NO_ERROR,"probe full MS texture allocation");
        glGenFramebuffers(1,&objects.fbo);if(objects.fbo)created();glBindFramebuffer(GL_FRAMEBUFFER,objects.fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER,depth?GL_DEPTH_STENCIL_ATTACHMENT:GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D_MULTISAMPLE,objects.texture,0);
        glDrawBuffer(depth?GL_NONE:GL_COLOR_ATTACHMENT0);glReadBuffer(depth?GL_NONE:GL_COLOR_ATTACHMENT0);demand(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE,"probe copy FBO incomplete");
        glBindFramebuffer(GL_READ_FRAMEBUFFER,0);glReadBuffer(GL_BACK);glDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer(roi[0],roi[1],roi[0]+roi[2],roi[1]+roi[3],roi[0],roi[1],roi[0]+roi[2],roi[1]+roi[3],depth?GL_DEPTH_BUFFER_BIT:GL_COLOR_BUFFER_BIT,GL_NEAREST);
        glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT|GL_FRAMEBUFFER_BARRIER_BIT);
        demand(glGetError()==GL_NO_ERROR,"probe same-format MS sample copy rejected");
        const char* cs=R"(#version 430
layout(local_size_x=8,local_size_y=8)in;uniform sampler2DMS source_samples;uniform ivec4 block_roi;uniform bool depth_mode;
layout(std430,binding=0)writeonly buffer Output{uvec4 values[];};
void main(){ivec2 q=ivec2(gl_GlobalInvocationID.xy);if(q.x>=block_roi.z||q.y>=block_roi.w)return;
for(int s=0;s<4;++s){vec4 v=texelFetch(source_samples,block_roi.xy+q,s);values[(q.y*block_roi.z+q.x)*4+s]=depth_mode?uvec4(floatBitsToUint(v.r),0,0,0):floatBitsToUint(v);}})";
        objects.shader=glCreateShader(GL_COMPUTE_SHADER);if(objects.shader)created();glShaderSource(objects.shader,1,&cs,nullptr);glCompileShader(objects.shader);GLint ok=0;glGetShaderiv(objects.shader,GL_COMPILE_STATUS,&ok);demand(ok!=0,"probe extraction shader compile");
        objects.program=glCreateProgram();if(objects.program)created();glAttachShader(objects.program,objects.shader);glLinkProgram(objects.program);glGetProgramiv(objects.program,GL_LINK_STATUS,&ok);demand(ok!=0,"probe extraction link");
        glUseProgram(objects.program);glUniform1i(glGetUniformLocation(objects.program,"source_samples"),0);glUniform1i(glGetUniformLocation(objects.program,"depth_mode"),depth?1:0);
        glGenBuffers(1,&objects.ssbo);if(objects.ssbo)created();glBindBuffer(GL_SHADER_STORAGE_BUFFER,objects.ssbo);glBufferData(GL_SHADER_STORAGE_BUFFER,GLsizeiptr(ssbo_bytes),nullptr,GL_STREAM_READ);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,0,objects.ssbo);
        demand(objects.ssbo&&glGetError()==GL_NO_ERROR,"probe ROI SSBO allocation");
        const auto path=m_output/(std::string(stage)+(depth?"-depth-samples.u32":"-color-samples.u32"));std::ofstream out(path,std::ios::binary);
        for(int y=0;y<roi[3];y+=rows){checkpoint();const int nrows=std::min(rows,roi[3]-y);const auto bytes=uint64_t(roi[2])*nrows*4u*16u;
            glUniform4i(glGetUniformLocation(objects.program,"block_roi"),roi[0],roi[1]+y,roi[2],nrows);glDispatchCompute(GLuint((roi[2]+7)/8),GLuint((nrows+7)/8),1);
            glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);demand(glGetError()==GL_NO_ERROR,"probe sample extraction");wait_gpu();
            glBindBuffer(GL_COPY_READ_BUFFER,objects.ssbo);glGetBufferSubData(GL_COPY_READ_BUFFER,0,GLsizeiptr(bytes),m_block.get());demand(glGetError()==GL_NO_ERROR,"probe sample read");
            out.write(reinterpret_cast<const char*>(m_block.get()),std::streamsize(bytes));}
        out.flush();demand(bool(out),"probe sample export");evidence[depth?"depth_path":"color_path"]=path.u8string();evidence["sample_file_bytes"]=uint64_t(roi[2])*roi[3]*4u*16u;
        evidence["private_fixed_sample_locations"]=true;evidence["full_ms_texture_bytes"]=texture_bytes;evidence["roi_ssbo_bytes"]=ssbo_bytes;
    }
    void export_roi_sources(const std::filesystem::path& tf,const Json& metadata){
        const auto viewport=m_tf_identity.at("viewport").get<std::array<int,4>>();const auto& roi=m_options.roi_gl;
        std::ifstream vertices(tf.empty()?m_reference_binary:tf,std::ios::binary),edges(std::filesystem::u8path(metadata.at("draw_edges_path").get<std::string>()),std::ios::binary);std::set<uint32_t> roots;
        if(tf.empty())vertices.seekg(96);
        const auto project=[&](const float* point){const auto view=m_tf_identity.at("view_model").get<std::array<float,16>>(),projection=m_tf_identity.at("projection").get<std::array<float,16>>();
            std::array<double,4> p{point[0],point[1],point[2],1},world{},clip{};
            for(size_t r=0;r<4;++r)for(size_t c=0;c<4;++c)world[r]+=view[r+4*c]*p[c];
            for(size_t r=0;r<4;++r)for(size_t c=0;c<4;++c)clip[r]+=projection[r+4*c]*world[c];return clip;};
        for(uint64_t i=0;i<m_lines;++i){if((i&4095u)==0)checkpoint();std::array<float,10> v{};std::array<uint32_t,8> edge{};uint32_t root=0;
            if(tf.empty()){
                std::array<int64_t,6> uv{};std::array<float,6> points{};vertices.read(reinterpret_cast<char*>(uv.data()),48);vertices.read(reinterpret_cast<char*>(points.data()),24);root=uint32_t(uv[0]);
                const auto a=project(points.data()),b=project(points.data()+3);for(size_t j=0;j<4;++j){v[j]=float(a[j]);v[5+j]=float(b[j]);}
            }else {vertices.read(reinterpret_cast<char*>(v.data()),40);edges.read(reinterpret_cast<char*>(edge.data()),32);root=edge[0];}
            demand(bool(vertices)&&(tf.empty()||bool(edges)),"probe ROI mapping truncated");for(const auto component:v)demand(std::isfinite(component),"probe post-VS nonfinite");
            bool include=v[3]<=0||v[8]<=0;
            if(!include){const double ax=(double(v[0])/v[3]+1)*viewport[2]/2,bx=(double(v[5])/v[8]+1)*viewport[2]/2;
                const double ay=(double(v[1])/v[3]+1)*viewport[3]/2,by=(double(v[6])/v[8]+1)*viewport[3]/2;
                include=std::max(ax,bx)>=roi[0]-2&&std::min(ax,bx)<=roi[0]+roi[2]+2&&std::max(ay,by)>=roi[1]-2&&std::min(ay,by)<=roi[1]+roi[3]+2;}
            if(include){roots.insert(root);demand(roots.size()<=8192,"probe ROI source root cap");}}
        const auto& positions=metadata.at("ssbo").at(1);const auto& indices=metadata.at("ssbo").at(2);
        demand(positions.at("buffer").get<GLint>()>0&&indices.at("buffer").get<GLint>()>0,"probe borrowed source buffers absent");
        GLint old=0;glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&old);const auto path=m_output/"actual-roi-source-roots.u32";std::ofstream out(path,std::ios::binary);
        try{for(const auto root:roots){checkpoint();std::array<uint32_t,13> record{};record[0]=root;
            demand(uint64_t(root)*12u+12u<=indices.at("size").get<uint64_t>(),"probe source facet bound");glBindBuffer(GL_COPY_READ_BUFFER,indices.at("buffer").get<GLuint>());
            glGetBufferSubData(GL_COPY_READ_BUFFER,GLintptr(indices.at("start").get<uint64_t>()+uint64_t(root)*12u),12,record.data()+1);
            for(size_t k=0;k<3;++k){demand(uint64_t(record[1+k])*12u+12u<=positions.at("size").get<uint64_t>(),"probe source vertex bound");
                glBindBuffer(GL_COPY_READ_BUFFER,positions.at("buffer").get<GLuint>());glGetBufferSubData(GL_COPY_READ_BUFFER,GLintptr(positions.at("start").get<uint64_t>()+uint64_t(record[1+k])*12u),12,record.data()+4+k*3);}
            demand(glGetError()==GL_NO_ERROR,"probe actual source vertex read");out.write(reinterpret_cast<const char*>(record.data()),52);}out.flush();demand(bool(out),"probe source export");}
        catch(...){glBindBuffer(GL_COPY_READ_BUFFER,GLuint(old));throw;}glBindBuffer(GL_COPY_READ_BUFFER,GLuint(old));
        m_draws["actual"]["roi_source_roots_path"]=path.u8string();m_draws["actual"]["roi_source_root_count"]=roots.size();m_draws["actual"]["roi_source_record_bytes"]=52;
        m_draws["actual"]["roi_source_selection"]=tf.empty()?"independent reference CPU projection broadphase; no actual GPU vertex observation":"actual TF clip-coordinate segment bounding boxes; 2px conservative margin";
    }
    std::filesystem::path m_output;std::function<void()> m_check;Options m_options;uint64_t m_reference_bytes=0,m_live=0,m_peak=0,m_lines=0;
    std::filesystem::path m_reference_binary;std::unique_ptr<Charge> m_charge;std::unique_ptr<uint8_t[]> m_block;
    int m_width=0,m_height=0;uint64_t m_created=0,m_deleted=0;bool m_deleted_ok=true,m_drained=true;
    GLuint m_tf_buffer=0,m_tf_object=0,m_tf_query=0;GLint m_old_tf=0,m_old_tf_generic=0,m_tf_program=0,m_tf_vao=0;
    bool m_tf_active=false,m_query_active=false;uint64_t m_tf_bytes=0;std::string m_tf_kind,m_error;Json m_tf_identity,m_tf_metadata,m_draws,m_stages,m_last_tf_reflection,m_last_draw_identity;
};
}
