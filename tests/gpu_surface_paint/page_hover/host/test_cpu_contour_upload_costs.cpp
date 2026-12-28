#include "../hierarchy/CpuPagePipelineCosts.hpp"
#include "../hierarchy/CpuSparseCore.hpp"
#include <glad/gl.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fake {
std::vector<std::string> calls;
uint64_t clocks=0;GLuint next=1;GLenum terminal=GL_CONDITION_SATISFIED;unsigned polls=0;
bool compile_failure=false,link_failure=false,buffer_failure=false;
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
uint64_t now()noexcept{++clocks;return clocks*1000u;}
void note(const char* name){calls.emplace_back(name);}
GLuint GLAD_API_PTR create_shader(GLenum){note("create_shader");return next++;}
void GLAD_API_PTR shader_source(GLuint,GLsizei,const GLchar*const*,const GLint*){note("shader_source");}
void GLAD_API_PTR compile_shader(GLuint){note("compile_shader");}
void GLAD_API_PTR shader_status(GLuint,GLenum,GLint* status){note("shader_status");*status=compile_failure?0:1;}
void GLAD_API_PTR shader_log(GLuint,GLsizei,GLsizei*,GLchar* text){text[0]='x';text[1]=0;}
void GLAD_API_PTR delete_shader(GLuint){note("delete_shader");}
GLuint GLAD_API_PTR create_program(){note("create_program");return next++;}
void GLAD_API_PTR attach_shader(GLuint,GLuint){note("attach_shader");}
void GLAD_API_PTR varyings(GLuint,GLsizei count,const GLchar*const* names,GLenum mode){
    note("varyings");require(count==2&&std::string(names[0])=="gl_Position"&&std::string(names[1])=="clipped"&&
        mode==GL_INTERLEAVED_ATTRIBS,"TF varying policy changed");
}
void GLAD_API_PTR link_program(GLuint){note("link_program");}
void GLAD_API_PTR program_status(GLuint,GLenum,GLint* status){note("program_status");*status=link_failure?0:1;}
void GLAD_API_PTR program_log(GLuint,GLsizei,GLsizei*,GLchar* text){text[0]='x';text[1]=0;}
void GLAD_API_PTR delete_program(GLuint){note("delete_program");}
void GLAD_API_PTR integer(GLenum,GLint* value){note("integer");*value=0;}
void GLAD_API_PTR integer64(GLenum,GLint64* value){note("integer64");*value=1ll<<30;}
void GLAD_API_PTR use_program(GLuint){note("use_program");}
void GLAD_API_PTR gen_buffers(GLsizei count,GLuint* values){note("gen_buffers");for(GLsizei i=0;i<count;++i)values[i]=next++;}
void GLAD_API_PTR bind_buffer(GLenum,GLuint){note("bind_buffer");}
void GLAD_API_PTR buffer_data(GLenum,GLsizeiptr,const void*,GLenum){note("buffer_data");}
void GLAD_API_PTR bind_base(GLenum,GLuint,GLuint){note("bind_base");}
GLenum GLAD_API_PTR error(){note("error");if(buffer_failure){buffer_failure=false;return GL_OUT_OF_MEMORY;}return GL_NO_ERROR;}
GLsync GLAD_API_PTR fence(GLenum condition,GLbitfield flags){note("fence");require(condition==GL_SYNC_GPU_COMMANDS_COMPLETE&&flags==0,"fence policy changed");return reinterpret_cast<GLsync>(uintptr_t(1));}
void GLAD_API_PTR flush(){note("flush");}
GLenum GLAD_API_PTR wait(GLsync,GLbitfield flags,GLuint64 timeout){note("wait");require(flags==GL_SYNC_FLUSH_COMMANDS_BIT&&timeout==1000000u,"wait policy changed");return ++polls<3u?GL_TIMEOUT_EXPIRED:terminal;}
void GLAD_API_PTR delete_sync(GLsync){note("delete_sync");}
void GLAD_API_PTR delete_buffers(GLsizei,const GLuint*){note("delete_buffers");}
void GLAD_API_PTR finish(){note("finish");}
void GLAD_API_PTR get_data(GLenum,GLintptr,GLsizeiptr,void*){note("get_data");}
void setup(){
    glad_glCreateShader=create_shader;glad_glShaderSource=shader_source;glad_glCompileShader=compile_shader;
    glad_glGetShaderiv=shader_status;glad_glGetShaderInfoLog=shader_log;glad_glDeleteShader=delete_shader;
    glad_glCreateProgram=create_program;glad_glAttachShader=attach_shader;glad_glTransformFeedbackVaryings=varyings;
    glad_glLinkProgram=link_program;glad_glGetProgramiv=program_status;glad_glGetProgramInfoLog=program_log;
    glad_glDeleteProgram=delete_program;glad_glGetIntegerv=integer;glad_glGetInteger64v=integer64;
    glad_glUseProgram=use_program;glad_glGenBuffers=gen_buffers;glad_glBindBuffer=bind_buffer;
    glad_glBufferData=buffer_data;glad_glBindBufferBase=bind_base;glad_glGetError=error;
    glad_glFenceSync=fence;glad_glFlush=flush;glad_glClientWaitSync=wait;glad_glDeleteSync=delete_sync;
    glad_glDeleteBuffers=delete_buffers;glad_glFinish=finish;glad_glGetBufferSubData=get_data;
}
void reset(){calls.clear();polls=0;terminal=GL_CONDITION_SATISFIED;compile_failure=link_failure=buffer_failure=false;}
}
namespace Slic3r::GUI::PageHoverTest {namespace {
struct RetiredBlockBuffers {std::array<GLuint,80> buffers{};GLsync fence=nullptr;uint64_t bytes=0;};
std::vector<RetiredBlockBuffers> retired_block_buffers;
uint64_t block_collected_bytes=0,block_deleted_buffers=0;
#include "../hierarchy/CpuContourProgram.hpp"
#include "../hierarchy/CpuContourUpload.hpp"
void cases(const std::string& directory) {
    using namespace fake;
    cpu_sparse::Selection selected;selected.contours.resize(3u);
    const auto upload=[&](cpu_sparse::UploadCosts* costs,bool cancel=false) {
        CpuContourUpload contour;contour.upload(selected,directory,11u,12u,[]{note("progress");},
            [](uint64_t bytes){require(bytes==96u,"payload admission changed");note("admit");},cancel,costs);
        require(contour.ready&&contour.submitted,"upload is not ready");
    };
    reset();const auto clock_before=clocks;upload(nullptr);const auto ordinary=calls;
    require(clocks==clock_before,"off upload read an added clock");
    reset();cpu_sparse::UploadCosts on;on.now=now;upload(&on);
    require(calls==ordinary,"timing changed GL/guard/admission call order");
    require(on.complete&&on.shader.compile.calls==2u&&on.shader.link.calls==1u&&on.buffer_data.calls==1u&&
        on.wait_polls==3u&&on.timeouts==2u&&on.condition_satisfied==1u&&on.wait_call.calls==3u&&
        on.wait_loop.ns>=on.wait_call.ns+on.wait_guard.ns&&on.end_us>=on.begin_us,"upload phase/wait accounting is incomplete");
    reset();cpu_sparse::UploadCosts tf;tf.now=now;tf.capture_vertices=true;upload(&tf);
    const auto varying=std::find(calls.begin(),calls.end(),"varyings"),link=std::find(calls.begin(),calls.end(),"link_program");
    require(varying<link&&std::count(calls.begin(),calls.end(),"varyings")==1,"TF was not configured before initial link");
    const auto tf_calls=calls;reset();cpu_sparse::UploadCosts capture_only;capture_only.enabled=false;capture_only.capture_vertices=true;
    const auto capture_clocks=clocks;upload(&capture_only);
    require(calls==tf_calls&&clocks==capture_clocks&&!capture_only.complete,
        "explicit TF capture without timings read clocks or changed GL order");
    reset();terminal=GL_WAIT_FAILED;cpu_sparse::UploadCosts failed;failed.now=now;
    bool caught=false;try{upload(&failed);}catch(const std::runtime_error&){caught=true;}
    require(caught&&!failed.complete&&failed.wait_failed==1u&&failed.wait_polls==3u&&failed.end_us>=failed.begin_us,
        "failed wait did not retain incomplete timing/status");
    retired_block_buffers.clear();reset();cpu_sparse::UploadCosts cancelled;cancelled.now=now;caught=false;
    try{upload(&cancelled,true);}catch(const std::runtime_error&){caught=true;}
    require(caught&&!cancelled.complete&&cancelled.fence_create_flush.calls==1u&&cancelled.wait_polls==0u&&
        !retired_block_buffers.empty(),"cancelled submitted buffer lost its retirement fence or timing");
    retired_block_buffers.clear();reset();compile_failure=true;cpu_sparse::UploadCosts shader_failed;shader_failed.now=now;caught=false;
    try{upload(&shader_failed);}catch(const std::runtime_error&){caught=true;}
    require(caught&&!shader_failed.complete&&shader_failed.shader.compile.calls==1u&&shader_failed.shader.link.calls==0u&&
        shader_failed.end_us>=shader_failed.begin_us,"shader failure timing is missing");
}
}}
int main(int argc,char** argv)try {
    fake::setup();fake::require(argc==2,"supply shader directory");
    Slic3r::GUI::PageHoverTest::cases(argv[1]);
    std::cout<<"Contour upload: same GL order, null clocks, shader/TF linkage, wait statuses, failure/cancel timing passed\n";return 0;
}catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
