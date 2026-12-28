#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <glad/gl.h>
#include <nlohmann/json.hpp>
#include <array>
#include <fstream>
#include <iostream>
#include <sstream>
#include <filesystem>
#include <chrono>
#include <stdexcept>
#include "tests/gpu_surface_paint/page_hover/hierarchy/CpuPageGpuProbe.hpp"
#include "tests/gpu_surface_paint/page_hover/hierarchy/CpuPagePipelineCosts.hpp"
namespace same_helper {
namespace cpu_sparse=Slic3r::GUI::PageHoverTest::cpu_sparse;
#include "tests/gpu_surface_paint/page_hover/hierarchy/CpuContourProgram.hpp"
}
using Json=nlohmann::json;
using Probe=Slic3r::GUI::PageHoverTest::large_oracle::CpuPageGpuProbe;
static void require(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
static GLADapiproc load_gl(const char* name){auto p=wglGetProcAddress(name);if(!p||p==reinterpret_cast<PROC>(1)||p==reinterpret_cast<PROC>(2)||p==reinterpret_cast<PROC>(3)||p==reinterpret_cast<PROC>(-1))p=GetProcAddress(GetModuleHandleA("opengl32.dll"),name);return reinterpret_cast<GLADapiproc>(p);}
struct Context {
    HWND window=nullptr,boot=nullptr;HDC dc=nullptr,bootdc=nullptr;HGLRC rc=nullptr,bootrc=nullptr;
    Context(){
        WNDCLASSA klass{};klass.style=CS_OWNDC;klass.lpfnWndProc=DefWindowProcA;klass.hInstance=GetModuleHandleA(nullptr);klass.lpszClassName="CompleteProbeSmokeOnly";
        require(RegisterClassA(&klass)!=0,"window class");
        boot=CreateWindowA(klass.lpszClassName,"",WS_POPUP,0,0,32,32,nullptr,nullptr,klass.hInstance,nullptr);require(boot!=nullptr,"bootstrap window");bootdc=GetDC(boot);
        PIXELFORMATDESCRIPTOR pf{};pf.nSize=sizeof(pf);pf.nVersion=1;pf.dwFlags=PFD_DRAW_TO_WINDOW|PFD_SUPPORT_OPENGL|PFD_DOUBLEBUFFER;pf.iPixelType=PFD_TYPE_RGBA;pf.cColorBits=32;pf.cAlphaBits=8;pf.cDepthBits=24;pf.cStencilBits=8;
        require(SetPixelFormat(bootdc,ChoosePixelFormat(bootdc,&pf),&pf)!=0,"bootstrap pixel format");bootrc=wglCreateContext(bootdc);require(bootrc&&wglMakeCurrent(bootdc,bootrc),"bootstrap context");
        using Choose=BOOL(WINAPI*)(HDC,const int*,const FLOAT*,UINT,int*,UINT*);
        const auto choose=reinterpret_cast<Choose>(wglGetProcAddress("wglChoosePixelFormatARB"));require(choose!=nullptr,"WGL_ARB_pixel_format unavailable; incomplete");
        window=CreateWindowA(klass.lpszClassName,"",WS_POPUP,0,0,32,32,nullptr,nullptr,klass.hInstance,nullptr);require(window!=nullptr,"MSAA window");dc=GetDC(window);
        // WGL_DRAW_TO_WINDOW/SUPPORT_OPENGL/DOUBLE_BUFFER/TYPE_RGBA/COLOR/ALPHA/DEPTH/STENCIL/SAMPLE_BUFFERS/SAMPLES.
        const int attrs[]={0x2001,1,0x2010,1,0x2011,1,0x2013,0x202B,0x2014,32,0x201B,8,0x2022,24,0x2023,8,0x2041,1,0x2042,4,0};
        int format=0;UINT count=0;require(choose(dc,attrs,nullptr,1,&format,&count)&&count==1,"RGBA8 D24S8 doublebuffer MSAA4 unsupported; incomplete");
        require(DescribePixelFormat(dc,format,sizeof(pf),&pf)!=0&&SetPixelFormat(dc,format,&pf)!=0,"MSAA pixel format");rc=wglCreateContext(dc);require(rc&&wglMakeCurrent(dc,rc),"MSAA context");
        require(gladLoadGL(load_gl)&&GLAD_GL_VERSION_4_4,"GL4.4 required");
        wglDeleteContext(bootrc);bootrc=nullptr;ReleaseDC(boot,bootdc);bootdc=nullptr;DestroyWindow(boot);boot=nullptr;
    }
    ~Context(){wglMakeCurrent(nullptr,nullptr);if(rc)wglDeleteContext(rc);if(bootrc)wglDeleteContext(bootrc);if(dc)ReleaseDC(window,dc);if(bootdc)ReleaseDC(boot,bootdc);if(window)DestroyWindow(window);if(boot)DestroyWindow(boot);}
};
static Json binding(GLuint index){GLint id=0,old=0;GLint64 start=0,size=0,storage=0;glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,index,&id);glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START,index,&start);glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE,index,&size);glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&old);if(id){glBindBuffer(GL_COPY_READ_BUFFER,GLuint(id));glGetBufferParameteri64v(GL_COPY_READ_BUFFER,GL_BUFFER_SIZE,&storage);}glBindBuffer(GL_COPY_READ_BUFFER,GLuint(old));return {{"binding",index},{"buffer",id},{"raw_start",start},{"raw_size",size},{"actual_storage",storage},{"error",glGetError()}};}
int main(int argc,char** argv){
    Json result={{"schema","real_probe_synthetic_complete_smoke_v1"},{"complete",false},{"original_model_evidence",false},{"acceptance_complete",false},{"correctness_qualified",false}};
    std::filesystem::path output;
    try {
        require(argc==4,"pass resident_contour.vs reference.vs fresh_absolute_output_directory");output=std::filesystem::u8path(argv[3]);require(output.is_absolute()&&!std::filesystem::exists(output)&&std::filesystem::create_directory(output),"fresh absolute output directory");
        Context context;result["vendor"]=reinterpret_cast<const char*>(glGetString(GL_VENDOR));result["renderer"]=reinterpret_cast<const char*>(glGetString(GL_RENDERER));result["version"]=reinterpret_cast<const char*>(glGetString(GL_VERSION));
        Slic3r::surface_paint_host_memory().set_limit(128ull<<20);
        Slic3r::surface_paint_host_memory().acquire(8ull<<20,Slic3r::SurfacePaintHostMemoryKind::Scratch);
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(60);
        auto check=[&]{require(wglGetCurrentContext()==context.rc,"context changed");require(std::chrono::steady_clock::now()<deadline,"smoke deadline");};
        std::array<GLuint,4> buffers{};std::array<GLuint,2> vaos{};glGenBuffers(4,buffers.data());glGenVertexArrays(2,vaos.data());
        const uint32_t edge[8]={0,1,0,0,0x80000000u,0,0,0},indices[3]={0,1,2};
        const float positions[9]={-.5f,-.5f,0,.5f,-.5f,0,0,.5f,0},endpoints[6]={-.5f,-.5f,0,.5f,-.5f,0};
        const void* data[]={edge,positions,indices};const GLsizeiptr sizes[]={32,36,12};const GLuint bindings[]={2,5,6};
        for(size_t i=0;i<3;++i){glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[i]);glBufferData(GL_SHADER_STORAGE_BUFFER,sizes[i],data[i],GL_STATIC_DRAW);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,bindings[i],buffers[i]);}
        result["initial_source_bindings"]=Json::array();for(GLuint i:{2u,5u,6u})result["initial_source_bindings"].push_back(binding(i));
        glBindVertexArray(vaos[1]);glBindBuffer(GL_ARRAY_BUFFER,buffers[3]);glBufferData(GL_ARRAY_BUFFER,sizeof(endpoints),endpoints,GL_STATIC_DRAW);glEnableVertexAttribArray(0);glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,12,nullptr);
        const char* fs="#version 430\nin float clipped;out vec4 color;void main(){if(clipped>0.)discard;color=vec4(1);}";
        std::array<GLuint,2> programs{};for(size_t i=0;i<2;++i)programs[i]=same_helper::program({{GL_VERTEX_SHADER,same_helper::read(argv[i+1])},{GL_FRAGMENT_SHADER,fs}},nullptr,true);
        const std::array<float,16> identity{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};const std::array<float,4> plane{};
        const auto bind_draw=[&](size_t i){glUseProgram(programs[i]);glBindVertexArray(vaos[i]);glUniformMatrix4fv(glGetUniformLocation(programs[i],"view_model_matrix"),1,GL_FALSE,identity.data());glUniformMatrix4fv(glGetUniformLocation(programs[i],"projection_matrix"),1,GL_FALSE,identity.data());glUniform4fv(glGetUniformLocation(programs[i],"clip_plane"),1,plane.data());glUniform1i(glGetUniformLocation(programs[i],"clip_active"),0);require(glGetError()==0,"draw setup");};
        glBindFramebuffer(GL_FRAMEBUFFER,0);glDrawBuffer(GL_BACK);glReadBuffer(GL_BACK);glViewport(0,0,32,32);glEnable(GL_MULTISAMPLE);glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LEQUAL);glDisable(GL_BLEND);glLineWidth(1);
        auto body=[](){glDepthMask(GL_TRUE);glClearColor(0,.5f,.55f,1);glClearDepth(1);glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT|GL_STENCIL_BUFFER_BIT);glDepthMask(GL_FALSE);};
        Json frame={{"request",1},{"parameter_generation",1},{"source_mesh_revision",1},{"source_commit_revision",1},{"seed_key",{0,0,0,0}},{"material",4},{"angle",90},{"clip_active",false},{"clip_plane",plane},{"view_model",identity},{"projection",identity},{"viewport",{0,0,32,32}},{"frame_serial",1},{"scope","synthetic stage-only; no current Page or GUI proof"}};
        const auto binary=output/"synthetic-reference-float.bin";{std::ofstream out(binary,std::ios::binary);std::array<char,96> header{};out.write(header.data(),header.size());const int64_t uv[6]={0,0,0,2147483648ll,0,1};out.write(reinterpret_cast<const char*>(uv),48);out.write(reinterpret_cast<const char*>(endpoints),24);}
        {
            Probe::Options options;options.capture_vertices=true;options.capture_samples=true;options.roi_gl={0,0,32,32};
            Probe probe(output/"gpu-probe",check,options,24,1,binary);
            try {
                body();bind_draw(0);probe.capture_samples("actual_base",frame);probe.begin_vertices("actual",frame);glDrawArrays(GL_LINES,0,2);probe.end_vertices();probe.capture_samples("actual_after",frame);
                frame["frame_serial"]=2;body();bind_draw(1);probe.capture_samples("reference_base",frame);probe.begin_vertices("reference",frame);glDrawArrays(GL_LINES,0,2);probe.end_vertices();probe.capture_samples("reference_after",frame);
                result["probe"]=probe.observation();require(result["probe"].at("complete").get<bool>(),"real probe incomplete");result["complete"]=true;
            }catch(const std::exception& error){if(probe.tf_active())probe.end_vertices();result["probe"]=probe.observation();result["error"]=error.what();}
        }
        Probe::retire_reference(vaos[1],buffers[3],programs[1],24,reinterpret_cast<uintptr_t>(context.rc));vaos[1]=buffers[3]=programs[1]=0;
        glUseProgram(0);glBindVertexArray(0);glDeleteProgram(programs[0]);glDeleteBuffers(4,buffers.data());glDeleteVertexArrays(2,vaos.data());
        result["retirement_after_release"]=Probe::retirement_observation();result["final_gl_error"]=glGetError();
        Slic3r::surface_paint_host_memory().release(8ull<<20,Slic3r::SurfacePaintHostMemoryKind::Scratch);result["host_used_after_release"]=Slic3r::surface_paint_host_memory().stats().used_bytes;
        require(result["final_gl_error"]==0&&result["host_used_after_release"]==0&&result["retirement_after_release"]["pending_bytes"]==0,"cleanup witness");
    }catch(const std::exception& error){result["error"]=error.what();result["complete"]=false;}
    if(!output.empty()&&std::filesystem::exists(output)){std::ofstream out(output/"smoke.json");out<<result.dump(2)<<'\n';}
    std::cout<<result.dump(2)<<'\n';return result.value("complete",false)?0:1;
}
