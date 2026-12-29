// Hidden WGL integration: uses the real renderer, opaque recipe and Page authority.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <glad/gl.h>
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/OpenGLManager.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include "slic3r/GUI/GLModel.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <algorithm>
#include <array>
#include "slic3r/GUI/Widgets/WebView.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/Acceleration.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/DisplayCache.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactDisplayTransfer.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageArchive.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageCache.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageReceipt.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Operations/HeightRange.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Thread.hpp"
#include <chrono>
#include <cstdlib>
#include <exception>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>
using namespace Slic3r;
using namespace Slic3r::GUI;
namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
GLADapiproc load_gl(const char* name) {
    void* p = reinterpret_cast<void*>(wglGetProcAddress(name));
    if (!p || p == reinterpret_cast<void*>(1) || p == reinterpret_cast<void*>(2) ||
        p == reinterpret_cast<void*>(3) || p == reinterpret_cast<void*>(-1)) {
        static HMODULE module = LoadLibraryA("opengl32.dll");
        p = reinterpret_cast<void*>(GetProcAddress(module, name));
    }
    return reinterpret_cast<GLADapiproc>(p);
}
std::string read(const std::string& path) {
    std::ifstream f(path, std::ios::binary); check(bool(f), "shader file");
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
GLuint compute(const std::string& path) {
    const auto source = read(path); const char* text = source.c_str();
    std::cout << "Compute shader input: " << path << " bytes=" << source.size()
              << " prefix=" << source.substr(0u, 64u) << '\n';
    GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 1, &text, nullptr); glCompileShader(shader);
    GLint ok = 0; glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[16384]{}; glGetShaderInfoLog(shader, sizeof(log), nullptr, log); std::cerr << log; }
    check(ok != 0, "compute shader compilation");
    GLuint program = glCreateProgram(); glAttachShader(program, shader); glLinkProgram(program); glDeleteShader(shader);
    glGetProgramiv(program, GL_LINK_STATUS, &ok); check(ok != 0, "compute shader link"); return program;
}
struct HiddenContext {
    HWND window = nullptr; HDC dc = nullptr; HGLRC context = nullptr;
    HiddenContext() {
        WNDCLASSA klass{}; klass.style = CS_OWNDC; klass.lpfnWndProc = DefWindowProcA;
        klass.hInstance = GetModuleHandleA(nullptr); klass.lpszClassName = "HeightCompactRecipeValidation";
        check(RegisterClassA(&klass) != 0, "window class");
        window = CreateWindowA(klass.lpszClassName, "", WS_OVERLAPPED, 0, 0, 96, 64,
            nullptr, nullptr, klass.hInstance, nullptr); check(window != nullptr, "hidden window");
        check(!IsWindowVisible(window), "test window must remain hidden"); dc = GetDC(window);
        PIXELFORMATDESCRIPTOR format{}; format.nSize = sizeof(format); format.nVersion = 1;
        format.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL; format.iPixelType = PFD_TYPE_RGBA;
        format.cColorBits = 24; format.cDepthBits = 24; format.cStencilBits = 8;
        check(SetPixelFormat(dc, ChoosePixelFormat(dc, &format), &format) != 0, "pixel format");
        context = wglCreateContext(dc); check(context && wglMakeCurrent(dc, context), "GL context");
        check(gladLoadGL(load_gl) && GLAD_GL_VERSION_4_3, "OpenGL 4.3 required");
        std::cout << "GL " << glGetString(GL_VERSION) << " | " << glGetString(GL_RENDERER) << '\n';
    }
    ~HiddenContext() { wglMakeCurrent(nullptr, nullptr); if(context) wglDeleteContext(context);
        if(window) { ReleaseDC(window, dc); DestroyWindow(window); } }
};
struct Target {
    GLuint fbo = 0, color = 0, depth = 0; static constexpr int width = 128, height = 96;
    Target() {
        glGenFramebuffers(1,&fbo); glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glGenRenderbuffers(1,&color); glBindRenderbuffer(GL_RENDERBUFFER,color);
        glRenderbufferStorage(GL_RENDERBUFFER,GL_RGBA8,width,height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_RENDERBUFFER,color);
        glGenRenderbuffers(1,&depth); glBindRenderbuffer(GL_RENDERBUFFER,depth);
        glRenderbufferStorage(GL_RENDERBUFFER,GL_DEPTH24_STENCIL8,width,height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_RENDERBUFFER,depth);
        check(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE,"target FBO");
        glViewport(0,0,width,height); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
    }
    void clear() const { glBindFramebuffer(GL_FRAMEBUFFER,fbo); glViewport(0,0,width,height);
        glDepthMask(GL_TRUE); glClearColor(0.04f,0.05f,0.06f,1.f); glClearDepth(1.);
        glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT|GL_STENCIL_BUFFER_BIT); }
    std::vector<uint8_t> pixels() const { std::vector<uint8_t> result(width*height*4);
        glBindFramebuffer(GL_READ_FRAMEBUFFER,fbo); glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0,0,width,height,GL_RGBA,GL_UNSIGNED_BYTE,result.data()); return result; }
    std::vector<float> depths() const { std::vector<float> result(width*height);
        glBindFramebuffer(GL_READ_FRAMEBUFFER,fbo);
        glReadPixels(0,0,width,height,GL_DEPTH_COMPONENT,GL_FLOAT,result.data()); return result; }
    ~Target() { glDeleteRenderbuffers(1,&depth);glDeleteRenderbuffers(1,&color);glDeleteFramebuffers(1,&fbo); }
};
GpuPaintArchiveNode uniform(uint32_t state) { return {state,1u,UINT32_MAX,0u}; }
std::shared_ptr<const GpuPaintWorkingPageArchive> mixed_archive(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& parent,
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& origin, const std::array<uint32_t,4>& colors) {
    const uint32_t source = origin->source_page_capacity;
    const uint32_t base = source + (parent ? parent->page_capacity() : 0u);
    GpuPaintArchiveInput input; input.base_page_capacity = base;
    input.facets = {0u,1u}; input.roots = {{255u,3u,base,7u},uniform(1u)};
    GpuPaintArchivePage page{};
    for(uint32_t child=0;child<4;++child) { const auto node=uniform(colors[child]);
        std::copy(node.begin(),node.end(),page.begin()+child*4u); }
    page[16]=UINT32_MAX;page[17]=7u;page[18]=3u;input.pages.push_back(page);
    auto archive = parent ? GpuPaintWorkingPageArchive::prepare(parent,2u,source,{input}) :
        GpuPaintWorkingPageArchive::prepare(origin,2u,source,{input});
    check(bool(archive),"archive fixture");return archive;
}
std::shared_ptr<const GpuPaintCanonicalPageReceipt> publish(
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    uint64_t stroke, uint64_t serial, GpuPaintCanonicalPageAuthorityOperation operation) {
    const auto before=owner->current_page_baseline(); auto rev=before.revision;
    ++rev.commit_revision;rev.stroke_id=stroke;
    auto receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
    check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(archive,rev,2u,
        SurfacePaintState::Unpainted,before.revision.commit_revision,serial,before.semantic_identity,
        operation,*receipt)==GpuPaintTerminalPageCandidateStatus::Prepared,"receipt fixture");
    const auto retention=owner->preflight_page_publication(receipt,rev,receipt->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken token;GpuPaintCanonicalStoreShadowReport report;
    check(owner->publish_terminal_page_transaction(receipt,rev,receipt->page_semantic_identity(),8u,
        retention,token,report)==GpuPaintCanonicalStoreShadowStatus::Published && owner->commit_page_publication(token),
        "Page publication"); return receipt;
}
std::shared_ptr<GpuPaintPagedStoreResidency> stage(
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,GLuint work,GLuint publish_program) {
    const auto current=owner->current_page_baseline(); GpuPaintPagedStoreResidencyRequest request;
    request.page_baseline=current;request.revision=current.revision;request.root_count=current.root_count;
    request.default_state=current.default_state;request.working_program=work;request.publish_program=publish_program;
    request.budget_bytes=256ull<<20;
    auto residency=std::make_shared<GpuPaintPagedStoreResidency>();residency->inherit_canonical_store_shadow_owner(owner);
    check(residency->stage(request),"Page residency stage");
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(20);
    while(residency->poll()==GpuPaintPagedStoreResidencyStatus::Pending) {
        check(std::chrono::steady_clock::now()<deadline,"Page residency timeout");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(residency->status()==GpuPaintPagedStoreResidencyStatus::Ready,"Page residency ready");return residency;
}
TriangleMesh mesh_fixture() {
    indexed_triangle_set its;
    // Height plane z=.4 aligns with the first-level edge. Child2 remains blue;
    // the other three subtriangles are repainted, preserving a real band edge.
    its.vertices={{-.85f,-.70f,0.f},{-.05f,-.70f,0.f},{-.45f,.70f,.8f},
                  {.12f,-.70f,.75f},{.90f,-.70f,.75f},{.51f,.70f,.75f}};
    its.indices={{0,1,2},{3,4,5}}; return TriangleMesh(its);
}
void initialize(GpuPaintRenderer& renderer,GpuPaintMeshResources& src,const TriangleMesh& mesh,
    const std::shared_ptr<GpuPaintPagedStoreResidency>& residency) {
    renderer.init_mesh_resources(src,0,mesh,1u,nullptr);src.lightweight_overlay=true;
    src.canonical_frame_cache_scope_isolated=true;src.paged_store_residency=residency;
    check(src.mesh_revision==1u&&src.domain_revision==1u,"fixture mesh/domain revisions");
    check(src.initialized&&src.source_position_buffer&&src.source_facet_normal_tbo_texture,"mesh fixture GL resources");
}
struct GlState {
    GLint program=0,array=0,element=0,active=0,depth_func=0,draw=0,read=0;
    GLboolean depth_mask=0,depth_test=0,offset=0;
    std::array<GLint,4> viewport{};
    std::array<GLint,8> textures{};
    static constexpr std::array<GLuint,8> units{{6,10,11,16,18,19,20,21}};
    static GlState get() { GlState s;glGetIntegerv(GL_CURRENT_PROGRAM,&s.program);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&s.array);glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING,&s.element);
        glGetIntegerv(GL_ACTIVE_TEXTURE,&s.active);glGetIntegerv(GL_DEPTH_FUNC,&s.depth_func);
        glGetBooleanv(GL_DEPTH_WRITEMASK,&s.depth_mask);s.depth_test=glIsEnabled(GL_DEPTH_TEST);
        s.offset=glIsEnabled(GL_POLYGON_OFFSET_FILL);glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&s.draw);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&s.read);glGetIntegerv(GL_VIEWPORT,s.viewport.data());
        for(size_t i=0;i<units.size();++i) {glActiveTexture(GL_TEXTURE0+units[i]);glGetIntegerv(GL_TEXTURE_BINDING_BUFFER,&s.textures[i]);}
        glActiveTexture(s.active);return s; }
    bool operator==(const GlState& b) const {return program==b.program&&array==b.array&&element==b.element&&active==b.active&&
        depth_func==b.depth_func&&depth_mask==b.depth_mask&&depth_test==b.depth_test&&offset==b.offset&&draw==b.draw&&
        read==b.read&&viewport==b.viewport&&textures==b.textures;}
};
void exercise_depth_readback() {
    uint64_t bytes=0u;
    check(gpu_paint_test_image_bytes(1535,992,bytes)&&bytes==18'272'736u,"aggregate image bytes include allocator overhead");
    check(!gpu_paint_test_image_bytes(8192,8192,bytes)&&!gpu_paint_test_image_bytes(-1,96,bytes),"aggregate image cap is hard");
    Target target;target.clear();
    std::vector<float> depth(Target::width*Target::height);
    std::vector<unsigned char> rgba(depth.size()*4u);
    glEnable(GL_SCISSOR_TEST);glScissor(2,3,5,7);glPixelStorei(GL_PACK_ALIGNMENT,8);
    GpuPaintTestDepthReadback state;
    glReadBuffer(GL_NONE);glBindFramebuffer(GL_READ_FRAMEBUFFER,0);
    const auto before=GlState::get();
    GLint pack=0,buffer=0,renderbuffer=0;glGetIntegerv(GL_READ_BUFFER,&buffer);
    glGetIntegerv(GL_RENDERBUFFER_BINDING,&renderbuffer);
    check(gpu_paint_test_read_frame(depth.data(),rgba.data(),depth.size(),Target::width,Target::height,state),"real direct single-sample depth readback");
    check(state.framebuffer_complete&&state.attachment_type==GL_RENDERBUFFER&&state.depth_format==GL_DEPTH24_STENCIL8,
        "actual complete depth attachment metadata");
    check(GlState::get()==before&&glIsEnabled(GL_SCISSOR_TEST)&&state.scissor_box==std::array<int,4>{{2,3,5,7}},"reader preserves draw/depth/scissor state");
    glGetIntegerv(GL_PACK_ALIGNMENT,&pack);check(pack==8,"reader restores pack alignment");
    GLint after_buffer=0,after_renderbuffer=0;glGetIntegerv(GL_READ_BUFFER,&after_buffer);
    check(buffer==after_buffer,"reader restores foreign read framebuffer buffer");
    glGetIntegerv(GL_RENDERBUFFER_BINDING,&after_renderbuffer);check(renderbuffer==after_renderbuffer,"reader restores renderbuffer binding");
    glBindFramebuffer(GL_READ_FRAMEBUFFER,target.fbo);glGetIntegerv(GL_READ_BUFFER,&after_buffer);
    check(after_buffer==GL_NONE,"reader restores source framebuffer read buffer");
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    check(std::all_of(depth.begin(),depth.end(),[](float x){return x==1.f;}),"whole target depth read, including background");
    glPixelStorei(GL_PACK_ROW_LENGTH,3);
    check(!gpu_paint_test_read_frame(depth.data(),nullptr,depth.size(),Target::width,Target::height,state)&&
        std::string(state.reason)=="unsupported_pack_or_pbo","nondefault pack is unavailable");
    GLint row=0;glGetIntegerv(GL_PACK_ROW_LENGTH,&row);check(row==3,"rejected pack state unchanged");glPixelStorei(GL_PACK_ROW_LENGTH,0);
    GLuint pbo=0;glGenBuffers(1,&pbo);glBindBuffer(GL_PIXEL_PACK_BUFFER,pbo);glBufferData(GL_PIXEL_PACK_BUFFER,4,nullptr,GL_STATIC_READ);
    check(!gpu_paint_test_read_frame(depth.data(),nullptr,depth.size(),Target::width,Target::height,state),"PBO cannot reinterpret host pointer");
    GLint bound=0;glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING,&bound);check(GLuint(bound)==pbo,"rejected PBO remains bound");
    glBindBuffer(GL_PIXEL_PACK_BUFFER,0);glDeleteBuffers(1,&pbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_RENDERBUFFER,0);
    check(!gpu_paint_test_read_frame(depth.data(),nullptr,depth.size(),Target::width,Target::height,state),"missing depth unavailable");
    glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_RENDERBUFFER,target.depth);
    glBindRenderbuffer(GL_RENDERBUFFER,target.color);glRenderbufferStorageMultisample(GL_RENDERBUFFER,2,GL_RGBA8,Target::width,Target::height);
    glBindRenderbuffer(GL_RENDERBUFFER,target.depth);glRenderbufferStorageMultisample(GL_RENDERBUFFER,2,GL_DEPTH24_STENCIL8,Target::width,Target::height);
    check(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE,"real MSAA negative fixture complete");
    check(!gpu_paint_test_read_frame(depth.data(),nullptr,depth.size(),Target::width,Target::height,state)&&
        std::string(state.reason)=="multisample_unavailable","MSAA cannot be directly read");
    check(glGetError()==GL_NO_ERROR,"negative readback tests introduce no GL errors");
    glDisable(GL_SCISSOR_TEST);glPixelStorei(GL_PACK_ALIGNMENT,4);
}

struct DefaultMsaaFixture {
    HWND window = nullptr, foreground = GetForegroundWindow();
    HDC dc = nullptr, previous_dc = wglGetCurrentDC();
    HGLRC context = nullptr, previous_context = wglGetCurrentContext();
    RECT screen{}, work{};
    bool armed = false, painted = false, restored = false, registered = false, cleanup_ok = true;
    GlState previous_state = GlState::get();
    std::array<GLint,4> previous_scissor_box{};
    GLboolean previous_scissor = GL_FALSE;
    GLint previous_pack = 0, previous_rbo = 0;
    std::exception_ptr failure;
    static constexpr const char* class_name = "DefaultMsaaReadbackValidation";
    static constexpr int extent = 64;

    static LRESULT CALLBACK procedure(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
        if (message == WM_NCCREATE) {
            auto* create = reinterpret_cast<CREATESTRUCTA*>(lp);
            SetWindowLongPtrA(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* self = reinterpret_cast<DefaultMsaaFixture*>(GetWindowLongPtrA(hwnd, GWLP_USERDATA));
        if (message == WM_PAINT && self && self->armed) {
            PAINTSTRUCT paint{};
            HDC paint_dc = BeginPaint(hwnd, &paint);
            struct End { HWND hwnd; PAINTSTRUCT& paint; ~End() { EndPaint(hwnd, &paint); } } end {hwnd, paint};
            try {
                check(!self->painted && paint_dc == self->dc, "one owned paint/DC required");
                self->painted = true;
                RECT expected {0,0,extent,extent};
                check(EqualRect(&paint.rcPaint,&expected), "full client paint update required");
                self->exercise(paint_dc);
            } catch (...) { self->failure = std::current_exception(); }
            return 0;
        }
        return DefWindowProcA(hwnd,message,wp,lp);
    }

    void ownership(HDC paint_dc) const {
        RECT client{}; check(GetClientRect(window,&client), "MSAA client rectangle");
        check(client.left==0&&client.top==0&&client.right==extent&&client.bottom==extent,
            "MSAA client dimensions changed");
        POINT corners[2] {{0,0},{extent,extent}};
        MapWindowPoints(window,nullptr,corners,2);
        RECT now {corners[0].x,corners[0].y,corners[1].x,corners[1].y};
        DWORD pid=0;GetWindowThreadProcessId(window,&pid);
        check(IsWindowVisible(window)&&!IsIconic(window)&&pid==GetCurrentProcessId()&&
            EqualRect(&now,&screen)&&screen.left>=work.left&&screen.top>=work.top&&
            screen.right<=work.right&&screen.bottom<=work.bottom&&GetForegroundWindow()==foreground,
            "default MSAA pixel ownership/window/foreground changed");
        struct Regions {
            HRGN visible=CreateRectRgn(0,0,0,0), expected=nullptr, missing=CreateRectRgn(0,0,0,0);
            ~Regions() { if(visible)DeleteObject(visible);if(expected)DeleteObject(expected);if(missing)DeleteObject(missing); }
        } regions;
        regions.expected=CreateRectRgn(screen.left,screen.top,screen.right,screen.bottom);
        check(regions.visible&&regions.expected&&regions.missing&&GetRandomRgn(paint_dc,regions.visible,SYSRGN)==1&&
            CombineRgn(regions.missing,regions.expected,regions.visible,RGN_DIFF)==NULLREGION,
            "default MSAA client is not fully owned in WM_PAINT");
        for(POINT point : {POINT{screen.left,screen.top},POINT{screen.right-1,screen.top},
                POINT{screen.left,screen.bottom-1},POINT{screen.right-1,screen.bottom-1}})
            check(GetAncestor(WindowFromPoint(point),GA_ROOT)==window,"default MSAA client is obscured");
    }

    void open() {
        glGetIntegerv(GL_SCISSOR_BOX,previous_scissor_box.data());
        previous_scissor=glIsEnabled(GL_SCISSOR_TEST);
        glGetIntegerv(GL_PACK_ALIGNMENT,&previous_pack);
        glGetIntegerv(GL_RENDERBUFFER_BINDING,&previous_rbo);
        using Extensions = const char* (WINAPI*)(HDC);
        using Choose = BOOL (WINAPI*)(HDC,const int*,const FLOAT*,UINT,int*,UINT*);
        using Query = BOOL (WINAPI*)(HDC,int,int,UINT,const int*,int*);
        auto extensions=reinterpret_cast<Extensions>(load_gl("wglGetExtensionsStringARB"));
        auto choose=reinterpret_cast<Choose>(load_gl("wglChoosePixelFormatARB"));
        auto query=reinterpret_cast<Query>(load_gl("wglGetPixelFormatAttribivARB"));
        check(extensions&&choose&&query,"WGL pixel format extension procedures");
        const char* advertised=extensions(previous_dc);check(advertised,"WGL extension string");
        const std::string names=" "+std::string(advertised)+" ";
        check(names.find(" WGL_ARB_pixel_format ")!=std::string::npos&&
            names.find(" WGL_ARB_multisample ")!=std::string::npos,"WGL default4x support required");
        WNDCLASSA klass{};klass.style=CS_OWNDC;klass.lpfnWndProc=procedure;
        klass.hInstance=GetModuleHandleA(nullptr);klass.lpszClassName=class_name;
        registered=RegisterClassA(&klass)!=0;
        check(registered,"default MSAA fixture class");
        check(SystemParametersInfoA(SPI_GETWORKAREA,0,&work,0),"default MSAA workarea");
        check(work.right-work.left>=extent+32&&work.bottom-work.top>=extent+32,"default MSAA workarea too small");
        window=CreateWindowExA(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,klass.lpszClassName,"",WS_POPUP,
            work.left+16,work.top+16,extent,extent,nullptr,nullptr,klass.hInstance,this);
        check(window!=nullptr,"default MSAA owned popup");dc=GetDC(window);check(dc!=nullptr,"default MSAA DC");
        // WGL_ARB_pixel_format / WGL_ARB_multisample constants; no fallback format.
        const int attributes[] {0x2001,TRUE,0x2010,TRUE,0x2011,TRUE,0x2013,0x202b,
            0x2015,8,0x2017,8,0x2019,8,0x201b,8,0x2022,24,0x2023,8,0x2041,1,0x2042,4,0};
        int format=0;UINT count=0;
        check(choose(dc,attributes,nullptr,1,&format,&count)&&count==1&&format>0,"actual default4x pixel format unavailable");
        const int requested[] {0x2011,0x2015,0x2017,0x2019,0x201b,0x2022,0x2023,0x2041,0x2042};
        int values[9]{};
        check(query(dc,format,0,9,requested,values)&&values[0]==TRUE&&values[1]>=8&&values[2]>=8&&
            values[3]>=8&&values[4]>=8&&values[5]>=24&&values[6]>=8&&values[7]==1&&values[8]==4,
            "selected WGL format does not prove double-buffered RGBA/depth/stencil4x");
        std::cout<<"Default MSAA fixture pixel_format="<<format<<" double_buffer="<<values[0]
            <<" rgba_bits="<<values[1]<<','<<values[2]<<','<<values[3]<<','<<values[4]
            <<" depth_bits="<<values[5]<<" stencil_bits="<<values[6]<<" sample_buffers="<<values[7]
            <<" samples="<<values[8]<<'\n';
        PIXELFORMATDESCRIPTOR descriptor{};
        check(DescribePixelFormat(dc,format,sizeof(descriptor),&descriptor)&&SetPixelFormat(dc,format,&descriptor),
            "set actual default4x pixel format");
        context=wglCreateContext(dc);check(context&&wglMakeCurrent(dc,context),"default MSAA context");
        check(gladLoadGL(load_gl)&&GLAD_GL_VERSION_4_3,"default MSAA OpenGL capabilities");
        GLint samples=0,buffers=0;GLboolean double_buffer=GL_FALSE;
        glGetIntegerv(GL_SAMPLES,&samples);glGetIntegerv(GL_SAMPLE_BUFFERS,&buffers);
        glGetBooleanv(GL_DOUBLEBUFFER,&double_buffer);
        check(samples==4&&buffers==1&&double_buffer==GL_TRUE,"actual default GL4x/double buffer required");
        ShowWindow(window,SW_SHOWNOACTIVATE);
        // Default-framebuffer pixels must belong to this short-lived fixture,
        // even when another application remains foreground. Never take focus.
        check(SetWindowPos(window,HWND_TOPMOST,0,0,0,0,
            SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE),"raise owned default MSAA fixture");
        POINT corners[2] {{0,0},{extent,extent}};MapWindowPoints(window,nullptr,corners,2);
        screen={corners[0].x,corners[0].y,corners[1].x,corners[1].y};
        check(GetForegroundWindow()==foreground,"fixture activated a foreground window");
        armed=true;check(InvalidateRect(window,nullptr,FALSE),"invalidate owned default MSAA client");
        check(UpdateWindow(window),"update default MSAA owned window");
        armed=false;
        check(painted&&!GetUpdateRect(window,nullptr,FALSE),"default MSAA paint missing or pending update");
        if(failure)std::rethrow_exception(failure);
    }

    void exercise(HDC paint_dc) {
        ownership(paint_dc);
        Target foreign;foreign.clear();
        glBindFramebuffer(GL_READ_FRAMEBUFFER,0);glReadBuffer(GL_NONE);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,0);glDrawBuffer(GL_BACK);glViewport(0,0,extent,extent);
        glDisable(GL_SCISSOR_TEST);glDepthMask(GL_TRUE);glClearDepth(.25);
        glClearColor(0.f,1.f,0.f,1.f);glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT);
        glDepthMask(GL_FALSE);glDepthFunc(GL_GREATER);glDisable(GL_DEPTH_TEST);
        glEnable(GL_SCISSOR_TEST);glScissor(2,3,5,7);glPixelStorei(GL_PACK_ALIGNMENT,8);
        glBindFramebuffer(GL_READ_FRAMEBUFFER,foreign.fbo);glReadBuffer(GL_COLOR_ATTACHMENT0);
        std::vector<float> depth(extent*extent),first;
        std::vector<unsigned char> rgba(depth.size()*4u);
        auto read=[&](float expected) {
            ownership(paint_dc);const auto before=GlState::get();
            GLint rbo=0;glGetIntegerv(GL_RENDERBUFFER_BINDING,&rbo);
            std::array<GLint,4> scissor_box{};glGetIntegerv(GL_SCISSOR_BOX,scissor_box.data());
            const GLboolean scissor=glIsEnabled(GL_SCISSOR_TEST);
            GpuPaintTestDepthReadback state;
            check(gpu_paint_test_read_frame(depth.data(),rgba.data(),depth.size(),extent,extent,state),"actual default4x readback");
            check(state.sample_buffers==1&&state.samples==4&&state.draw_fbo==0&&state.prior_read_fbo==GLint(foreign.fbo)&&
                state.actual_capture_read_fbo==0&&state.actual_double_buffer&&state.actual_color_read_buffer==GL_BACK&&
                std::string(state.resolve)=="default_framebuffer_implementation_resolved_depth_f32_v1",
                "truthful default4x method/source metadata");
            check(GlState::get()==before,"default4x readback changed GL state");
            std::array<GLint,4> after_scissor{};glGetIntegerv(GL_SCISSOR_BOX,after_scissor.data());
            check(glIsEnabled(GL_SCISSOR_TEST)==scissor&&after_scissor==scissor_box,"default4x scissor restore");
            GLint value=0;glGetIntegerv(GL_PACK_ALIGNMENT,&value);check(value==8,"default4x pack restore");
            glGetIntegerv(GL_RENDERBUFFER_BINDING,&value);check(value==rbo,"default4x RBO binding restore");
            glGetIntegerv(GL_READ_BUFFER,&value);check(value==GL_COLOR_ATTACHMENT0,"foreign read buffer restore");
            glBindFramebuffer(GL_READ_FRAMEBUFFER,0);glGetIntegerv(GL_READ_BUFFER,&value);check(value==GL_NONE,"default source read buffer restore");
            glBindFramebuffer(GL_READ_FRAMEBUFFER,foreign.fbo);
            check(std::all_of(depth.begin(),depth.end(),[&](float x){return std::abs(x-expected)<=1e-5f;}),
                "default4x all-pixel known depth oracle");
            for(size_t i=0;i<depth.size();++i)
                check(rgba[4*i]==0u&&rgba[4*i+1]==255u&&rgba[4*i+2]==0u&&rgba[4*i+3]==255u,"default4x BACK RGBA oracle");
            check(glGetError()==GL_NO_ERROR,"default4x checked GL errors");ownership(paint_dc);
        };
        read(.25f);first=depth;read(.25f);check(depth==first,"default4x identical repeated depth");
        glDisable(GL_SCISSOR_TEST);glDepthMask(GL_TRUE);glClearDepth(.75);glClear(GL_DEPTH_BUFFER_BIT);
        glDepthMask(GL_FALSE);glEnable(GL_SCISSOR_TEST);read(.75f);
        size_t changed=0;for(size_t i=0;i<depth.size();++i)changed+=std::abs(first[i]-depth[i])>1e-5f;
        check(changed==depth.size(),"default4x deliberate depth change must affect every pixel");
        GpuPaintTestDepthReadback rejected;
        const auto known=depth;
        glPixelStorei(GL_PACK_ROW_LENGTH,3);
        check(!gpu_paint_test_read_frame(depth.data(),nullptr,depth.size(),extent,extent,rejected)&&
            std::string(rejected.reason)=="unsupported_pack_or_pbo"&&depth==known,"default4x pack must reject before read");
        GLint row=0;glGetIntegerv(GL_PACK_ROW_LENGTH,&row);check(row==3,"default4x rejected pack unchanged");
        glPixelStorei(GL_PACK_ROW_LENGTH,0);
        struct PackBuffer { GLuint name=0; ~PackBuffer(){if(name)glDeleteBuffers(1,&name);} } pack;
        glGenBuffers(1,&pack.name);glBindBuffer(GL_PIXEL_PACK_BUFFER,pack.name);
        glBufferData(GL_PIXEL_PACK_BUFFER,4,nullptr,GL_STATIC_READ);
        check(!gpu_paint_test_read_frame(depth.data(),nullptr,depth.size(),extent,extent,rejected)&&
            std::string(rejected.reason)=="unsupported_pack_or_pbo"&&depth==known,"default4x PBO cannot reinterpret host pointer");
        GLint bound=0;glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING,&bound);
        check(GLuint(bound)==pack.name,"default4x rejected PBO unchanged");glBindBuffer(GL_PIXEL_PACK_BUFFER,0);
        check(glGetError()==GL_NO_ERROR,"default4x negatives GL errors");
        ownership(paint_dc);
    }

    void close() noexcept {
        armed=false;
        if(context) {
            restored=wglMakeCurrent(previous_dc,previous_context)&&gladLoadGL(load_gl)&&GLAD_GL_VERSION_4_3;
            if(restored) {
                std::array<GLint,4> box{};GLint pack=0,rbo=0;
                glGetIntegerv(GL_SCISSOR_BOX,box.data());glGetIntegerv(GL_PACK_ALIGNMENT,&pack);
                glGetIntegerv(GL_RENDERBUFFER_BINDING,&rbo);
                restored=GlState::get()==previous_state&&box==previous_scissor_box&&
                    glIsEnabled(GL_SCISSOR_TEST)==previous_scissor&&pack==previous_pack&&rbo==previous_rbo;
            } else { cleanup_ok=false; wglMakeCurrent(nullptr,nullptr); }
            if(wglDeleteContext(context))context=nullptr;else cleanup_ok=false;
        }
        // CS_OWNDC is private: DestroyWindow releases this DC, not ReleaseDC.
        if(!context&&window){if(DestroyWindow(window)){window=nullptr;dc=nullptr;}else cleanup_ok=false;}
        if(registered&&!context&&!dc&&!window){
            if(UnregisterClassA(class_name,GetModuleHandleA(nullptr)))registered=false;else cleanup_ok=false;
        }
    }
    ~DefaultMsaaFixture(){close();}
};

void exercise_default_msaa_readback() {
    DefaultMsaaFixture fixture;fixture.open();fixture.close();
    check(fixture.restored&&fixture.cleanup_ok&&!fixture.context&&!fixture.dc&&!fixture.window&&!fixture.registered&&
        wglGetCurrentDC()==fixture.previous_dc&&wglGetCurrentContext()==fixture.previous_context&&
        GetForegroundWindow()==fixture.foreground,"default MSAA original context/GLAD/foreground restore");
    std::cout<<"PASS default_msaa_depth_readback source_fbo=0 samples=4 double_buffer=1 pixels=4096 initial=0.25 repeat_exact=1 changed=4096 state_restored=1 ownership=wm_paint_sysrgn\n";
}


void exercise(GLuint work,GLuint publish_program) {
    auto origin=CanonicalPageSource::create_default(2u,SurfacePaintState::Unpainted);
    auto owner=std::make_shared<GpuPaintCanonicalStoreOwner>();GpuPaintCanonicalStoreShadowReport shadow;
    check(owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(origin,{1u,1u,1u,0u}),8u,shadow)
        ==GpuPaintCanonicalStoreShadowStatus::Seeded,"implicit Page seed");
    auto predecessor_archive=mixed_archive(nullptr,origin,{{1u,2u,2u,1u}});
    auto predecessor_receipt=publish(owner,predecessor_archive,1u,1u,GpuPaintCanonicalPageAuthorityOperation::Brush);
    const auto predecessor=owner->current_page_baseline();auto predecessor_residency=stage(owner,work,publish_program);
    GpuPaintRenderer renderer;GpuPaintMeshResources src,oracle;
    const auto mesh=mesh_fixture();initialize(renderer,src,mesh,predecessor_residency);
    Target target;
    auto* shader=wxGetApp().get_shader("gpu_paint_gouraud");check(shader!=nullptr,"real Gouraud registry shader");
    std::vector<ColorRGBA> palette{{.8f,.8f,.8f,1.f},{.1f,.85f,.2f,1.f},{.15f,.25f,.95f,1.f},{.95f,.55f,.05f,1.f}};
    Transform3d identity=Transform3d::Identity();const std::array<float,4> clipping{{0.f,0.f,0.f,1.f}};
    GpuPaintIndexedBodyGuides guides;guides.z_range={{-100.f,100.f}};
    GpuPaintHeightRangePreview preview;preview.bands={{{-.1f,.4f}}};preview.z_row=Vec3f(0.f,0.f,1.f);
    preview.stroke_id=2u;preview.revision=9u;preview.target_state=3u;
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    unsigned attempts=0;
    for(;;) {
        target.clear();shader->start_using();++attempts;
        const bool drawn=renderer.render_page_height_snapshot(src,palette,identity,identity,identity,clipping,
            false,7u,predecessor,&preview,&guides);
        if(drawn&&src.page_frame_snapshot.valid&&src.height_compact_recipe&&src.compact_mixed_ready)break;
        if(std::chrono::steady_clock::now()>=deadline) {
            std::cerr<<"capture status="<<src.last_page_recovery_status<<" fallback="<<src.page_frame_fallback_reason
                <<" projection="<<bool(src.root_display_projection)<<" compact="<<src.compact_mixed_ready<<'\n';
            check(false,"complete height compact capture timeout"); }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto captured=target.pixels();check(src.last_render_compact_display&&!src.last_render_provisional,"capture exact compact");
    const auto root_buffer=src.root_display_buffer,mixed_buffer=src.compact_mixed_root_buffer,group_buffer=src.compact_mixed_group_buffer;
    auto projection=src.root_display_projection;
    auto successor_archive=mixed_archive(predecessor_archive,origin,{{3u,3u,2u,3u}});
    auto successor_receipt=publish(owner,successor_archive,2u,7u,GpuPaintCanonicalPageAuthorityOperation::HeightRange);
    const auto published=owner->current_page_baseline();auto published_residency=stage(owner,work,publish_program);
    src.paged_store_residency=published_residency;
    check(renderer.adopt_page_height_snapshot(src,preview,predecessor,published,7u),"real height snapshot adoption");
    check(renderer.committed_page_height_geometry_stroke(src)==2u,"opaque recipe armed by exact publication");
    // Large snapshots need not have an optional geometry recipe. Guides are live UI.
    auto saved_recipe = src.height_compact_recipe;
    src.height_compact_recipe.reset();
    auto moving_guides = guides;
    moving_guides.height_hover_active = true;
    moving_guides.height_hover_z = {.3f, .6f};
    const auto snapshot_fbo = src.hover_frame_cache_fbo;
    target.clear(); shader->start_using();
    check(renderer.render_page_height_snapshot(src,palette,identity,identity,identity,clipping,
        false,7u,published,nullptr,&moving_guides),"height guide must reuse snapshot without geometry recipe");
    const auto guided_pixels = target.pixels();
    check(guided_pixels != captured, "height guide must remain visible after snapshot restore");
    target.clear(); shader->start_using();
    check(renderer.render_page_height_snapshot(src,palette,identity,identity,identity,clipping,
        false,7u,published,nullptr,&guides),"leaving height tool must reuse painted snapshot");
    check(target.pixels()==captured && src.hover_frame_cache_fbo==snapshot_fbo &&
        src.page_frame_snapshot.hits>=2u,"guide removal must restore exact paint without a new allocation");
    check(owner->current_page_baseline().semantic_identity==published.semantic_identity,
        "guide changes must not mutate Page authority");
    src.page_frame_snapshot.display_only = true;
    target.clear(); shader->start_using();
    check(renderer.render_page_height_snapshot(src,palette,identity,identity,identity,clipping,
        false,7u,published,nullptr,&guides) && src.last_render_provisional &&
        !src.last_render_compact_display && target.pixels()==captured,
        "temporary commit image must stay provisional, with exact retained pixels");
    target.clear(); shader->start_using();
    check(!renderer.render_page_height_snapshot(src,palette,identity,identity,identity,clipping,
        false,8u,published,nullptr,&guides) && !src.page_frame_snapshot.valid,
        "changed background must reject a provisional commit image");
    src.height_compact_recipe = std::move(saved_recipe);

    check(src.compact_display_history_cache.size()==1u&&!src.root_display_projection&&src.root_display_buffer==0u&&
        src.compact_mixed_root_buffer==0u&&src.compact_mixed_group_buffer==0u,"history must move GL ownership");
    const auto& parked=src.compact_display_history_cache.front();const auto retained=parked.retained_bytes;
    check(parked.root_display_buffer==root_buffer&&parked.mixed_root_buffer==mixed_buffer&&parked.mixed_group_buffer==group_buffer&&
        parked.projection==projection&&!projection->archive&&!projection->compact_reuse&&!projection->compact_reuse_baseline&&
        projection->labels.empty()&&projection->compact_mixed_roots.empty()&&projection->compact_group_words.empty(),
        "parked recipe retained CPU payload or duplicated geometry");
    auto cache=published_residency->view().cow_parent_page_cache;check(bool(cache),"current Page cache");
    const auto uploaded=cache->uploaded_bytes,evictions=cache->eviction_count,loads=cache->timing.loaded_blocks;
    Transform3d camera=Transform3d::Identity();camera.translate(Vec3d(.09,.06,-.05));
    camera.rotate(Eigen::AngleAxisd(.12,Vec3d::UnitZ()));
    target.clear();shader->start_using();glActiveTexture(GL_TEXTURE3);glDisable(GL_DEPTH_TEST);glDepthFunc(GL_GREATER);
    glDepthMask(GL_FALSE);glEnable(GL_POLYGON_OFFSET_FILL);
    const auto state=GlState::get();
    check(renderer.render_page_height_snapshot(src,palette,identity,camera,identity,clipping,false,7u,published,nullptr,&guides),
        "real null-preview current-camera recipe redraw");
    check(GlState::get()==state,"recipe redraw must restore GL bindings/depth state");
    const auto recipe_pixels=target.pixels();check(recipe_pixels!=captured,"camera change cannot restore old pixels");
    size_t green_pixels=0u,blue_pixels=0u,orange_pixels=0u;
    for(size_t i=0;i<recipe_pixels.size();i+=4u) {
        const auto r=recipe_pixels[i],g=recipe_pixels[i+1u],b=recipe_pixels[i+2u];
        if(g>r+20u&&g>b+20u)++green_pixels;
        if(b>r+20u&&b>g+20u)++blue_pixels;
        if(r>g+20u&&g>b+20u)++orange_pixels;
    }
    check(green_pixels>20u&&blue_pixels>20u&&orange_pixels>20u,
        "oracle comparison must contain uniform, retained Mixed and painted band pixels");
    check(src.page_frame_snapshot.valid&&src.page_frame_snapshot.committed&&src.last_render_compact_display&&
        !src.last_render_provisional&&!src.root_display_projection&&src.root_display_buffer==0u&&
        src.compact_display_history_cache.front().projection==projection&&src.compact_display_history_cache.front().retained_bytes==retained,
        "recipe redraw created fresh projection or provisional result");
    check(cache->uploaded_bytes==uploaded&&cache->eviction_count==evictions&&cache->timing.loaded_blocks==loads,
        "recipe redraw must not load or upload Page blocks");
    initialize(renderer,oracle,mesh,published_residency);
    for(;;) {
        target.clear();shader->start_using();
        const bool drawn=renderer.render_page_recovery(oracle,palette,identity,camera,identity,clipping,false,&guides,nullptr,true);
        if(drawn&&!oracle.last_render_provisional)break;
        check(std::chrono::steady_clock::now()<deadline,"independent current Page oracle timeout");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto exact=target.pixels();size_t channels=0;unsigned maximum=0;
    for(size_t i=0;i<exact.size();++i) {unsigned d=unsigned(std::abs(int(exact[i])-int(recipe_pixels[i])));
        maximum=std::max(maximum,d);if(d>2u)++channels;}
    std::cout<<"REAL_RENDER capture_attempts="<<attempts<<" changed_camera=1 recipe_vs_exact_bad_channels="<<channels
        <<" max_difference="<<maximum<<" parked_root_buffer="<<root_buffer<<" parked_group_buffer="<<group_buffer
        <<" retained_bytes="<<retained<<" page_uploaded_delta="<<(cache->uploaded_bytes-uploaded)
        <<" green_pixels="<<green_pixels<<" blue_pixels="<<blue_pixels<<" orange_pixels="<<orange_pixels<<'\n';
    check(channels==0u,"sealed height recipe differs from exact published Page pixels");
    // A palette change is part of the live context and must shade the old geometry again.
    palette[3]=ColorRGBA(.9f,.1f,.8f,1.f);target.clear();shader->start_using();
    check(renderer.render_page_height_snapshot(src,palette,identity,camera,identity,clipping,false,7u,published,nullptr,&guides),
        "recipe palette redraw");const auto recolored=target.pixels();check(recolored!=recipe_pixels,"palette must be current");
    target.clear();shader->start_using();check(renderer.render_page_recovery(oracle,palette,identity,camera,identity,clipping,
        false,&guides,nullptr,true),"oracle palette redraw");check(target.pixels()==recolored,"recipe palette exact pixels");
    check(!src.root_display_projection&&src.compact_display_history_cache.front().mixed_group_buffer==group_buffer,
        "repeated recipe redraw changed geometry ownership");
    // Match the production caller: an Undo supplies the actual current Page,
    // while the formerly-published GPU residency is still installed. It cannot
    // consume that old recipe or its cached pixels as the Undo value.
    GpuPaintCanonicalStoreHistoryPreflight undo,redo;
    GpuPaintCanonicalPageBaseline history_target;GpuPaintCanonicalStoreShadowReport history_report;
    check(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,undo,
        history_target,history_report)==GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&
        owner->commit_history_transition(undo,history_report)==GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "real owner Undo");
    check(owner->current_page_baseline().revision==predecessor.revision,"Undo current Page fixture");
    target.clear();shader->start_using();
    check(!renderer.render_page_height_snapshot(src,palette,identity,camera,identity,clipping,false,7u,
        owner->current_page_baseline(),nullptr,&guides),"Undo cannot consume the prior published recipe");
    check(!renderer.render_page_recovery(src,palette,identity,camera,identity,clipping,false,&guides,
        &preview,true,true),"public recipe flag cannot bypass exact current Page proof");
    check(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,redo,
        history_target,history_report)==GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&
        owner->commit_history_transition(redo,history_report)==GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "real owner Redo");
    target.clear();shader->start_using();
    check(renderer.render_page_height_snapshot(src,palette,identity,camera,identity,clipping,false,7u,
        owner->current_page_baseline(),nullptr,&guides)&&target.pixels()==recolored,
        "Redo exact same Page may redraw retained recipe");
    check(!src.root_display_projection&&src.compact_display_history_cache.front().mixed_group_buffer==group_buffer&&
        cache->uploaded_bytes==uploaded&&cache->eviction_count==evictions&&cache->timing.loaded_blocks==loads,
        "Undo/Redo must preserve geometry ownership and no Page upload");
    src.pending_input_words.push_back({0.f,0.f,0.f,0.f});target.clear();shader->start_using();
    check(!renderer.render_page_height_snapshot(src,palette,identity,camera,identity,clipping,false,7u,published,nullptr,&guides),
        "new input must reject committed recipe");src.pending_input_words.clear();
    check(owner->current_page_baseline().revision==published.revision,"display changed Page authority");
    renderer.release_mesh_resources(oracle);renderer.release_mesh_resources(src);
    predecessor_residency->release();published_residency->release();check(glGetError()==GL_NO_ERROR,"final GL error");
    std::cout<<"PASS real height compact recipe: opaque capture/publication/current-camera oracle/GL restore/no Page upload/Undo-Redo/input rejection\n";
}
// The ordinary scene must retain an exact Page when the optional compact
// derivative is unavailable. This uses the production source/Page transfer,
// the real Scene render_mesh call and a separately staged current Page oracle.
void exercise_indexed_page_handoff(GLuint work, GLuint publish_program) {
    const char* previous_setting = std::getenv("CREALITY_GPU_PAINT_COMPACT_DISPLAY");
    const std::string saved_setting = previous_setting ? previous_setting : "";
    struct RestoreSetting { std::string value; ~RestoreSetting() {
        _putenv_s("CREALITY_GPU_PAINT_COMPACT_DISPLAY", value.c_str()); } } restore{saved_setting};
    check(_putenv_s("CREALITY_GPU_PAINT_COMPACT_DISPLAY", "0") == 0, "disable only optional compact derivative");
    indexed_triangle_set its = mesh_fixture().its;
    const int offset = int(its.vertices.size());
    its.vertices.insert(its.vertices.end(), {{-.30f,.76f,.20f},{.30f,.76f,.20f},{0.f,.97f,.20f}});
    its.indices.emplace_back(offset, offset+1, offset+2);
    const TriangleMesh mesh(its);
    const uint32_t facets = uint32_t(mesh.facets_count());
    auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
    auto owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
    GpuPaintCanonicalStoreShadowReport report;
    check(owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
        origin,{1u,1u,1u,0u}),8u,report)==GpuPaintCanonicalStoreShadowStatus::Seeded,"Page-only handoff seed");
    const uint32_t source = origin->source_page_capacity;
    GpuPaintArchivePage page{};
    for(uint32_t child=0;child<4;++child) {
        const auto node=uniform(child==2u?2u:3u);
        std::copy(node.begin(),node.end(),page.begin()+child*4u);
    }
    page[16]=UINT32_MAX;page[17]=7u;page[18]=3u;
    // Facet 2 is deliberately absent: its implicit/unpainted source geometry
    // disappeared in the reported regression while the selection outline stayed.
    auto archive=GpuPaintWorkingPageArchive::prepare(origin,facets,source,
        {{source,{0u,1u},{{255u,3u,source,7u},uniform(1u)},{page}}});
    auto receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
    check(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
        archive,{1u,1u,2u,1u},facets,SurfacePaintState::Unpainted,1u,7u,
        origin->page_semantic_tree->identity,GpuPaintCanonicalPageAuthorityOperation::HeightRange,
        *receipt)==GpuPaintTerminalPageCandidateStatus::Prepared,"Page-only exact terminal receipt");
    auto retention=owner->preflight_page_publication(receipt,receipt->revision(),receipt->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;
    check(owner->publish_terminal_page_transaction(receipt,receipt->revision(),receipt->page_semantic_identity(),
        8u,retention,transaction,report)==GpuPaintCanonicalStoreShadowStatus::Published &&
        owner->commit_page_publication(transaction),"Page-only exact publication");
    const auto baseline=owner->current_page_baseline();
    const auto value=owner->current();
    check(baseline.page_authority && !value->cpu_backed(),"Page-only handoff must not materialize a Store");
    GpuPaintRenderer renderer; GpuPaintMeshResources src,dst,oracle;
    auto residency=stage(owner,work,publish_program);
    renderer.init_committed_scene_indexed_resources(src,0,mesh,1u,1u);
    src.paged_store_residency=residency;
    check(src.initialized && src.indexed_source_visibility.valid() && !src.root_display_projection &&
        !src.compact_mixed_ready,"fixture must have complete source and Page without compact data");
    const GLuint positions=src.source_position_buffer, indices=src.source_facet_index_buffer,
        normals=src.source_facet_normal_ssbo;
    auto wrong=baseline; ++wrong.revision.commit_revision;
    check(!gpu_paint_compact_display_transfer_ready(src,wrong),"wrong Page revision rejected before ownership move");
    wrong=baseline;wrong.semantic_identity.visible_hash^=1u;
    check(!gpu_paint_compact_display_transfer_ready(src,wrong),"wrong semantic Page rejected before ownership move");
    check(src.source_position_buffer==positions && src.paged_store_residency==residency && owner->current()==value,
        "rejected preparation must retain source and Page authority");
    // This is the pre-fix RED assertion: transfer incorrectly required a compact
    // tree even though exact indexed source and verified Page were complete.
    check(gpu_paint_compact_display_transfer_ready(src,baseline),
        "exact indexed Page handoff must remain available without optional compact display");
    GpuPaintCompactDisplayTransfer transfer;
    check(gpu_paint_take_compact_display(src,baseline,transfer) && transfer.source_valid(),
        "take exact source and Page without compact display");
    check(src.source_position_buffer==0u && src.source_facet_index_buffer==0u &&
        !transfer.display.projection,"Page-only transfer cannot forge compact coverage");
    check(gpu_paint_adopt_indexed_source(dst,transfer) && gpu_paint_adopt_paged_residency(dst,transfer),
        "scene adopts original source and exact Page without allocation");
    check(dst.source_position_buffer==positions && dst.source_facet_index_buffer==indices &&
        dst.source_facet_normal_ssbo==normals && dst.paged_store_residency==residency &&
        !dst.root_display_projection && !dst.compact_mixed_ready,"scene must share exact original GL names and Page owner");
    auto oracle_residency=stage(owner,work,publish_program);
    renderer.init_committed_scene_indexed_resources(oracle,0,mesh,1u,1u);
    oracle.paged_store_residency=oracle_residency;
    Target target; auto* shader=wxGetApp().get_shader("gpu_paint_gouraud");
    check(shader!=nullptr,"Page-only scene shader");
    std::vector<ColorRGBA> palette{{.8f,.8f,.8f,1.f},{.1f,.85f,.2f,1.f},{.15f,.25f,.95f,1.f},{.95f,.55f,.05f,1.f}};
    Transform3d identity=Transform3d::Identity(),camera=Transform3d::Identity();
    camera.translate(Vec3d(.02,-.015,-.02));
    const std::array<float,4> clipping{{0.f,0.f,0.f,1.f}};
    GpuPaintIndexedBodyGuides guides;guides.z_range={{-100.f,100.f}};
    auto draw=[&](GpuPaintMeshResources& resources) {
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(20);
        for(;;) {
            target.clear();glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LESS);glDepthMask(GL_TRUE);
            shader->start_using();shader->set_uniform("z_range",guides.z_range);
            shader->set_uniform("clipping_plane",clipping);shader->set_uniform("gpu_height_preview_enabled",false);
            shader->set_uniform("slope.actived",false);
            // Match SceneOverlayRenderer's complete-value production call.
            const bool rendered=renderer.render_mesh(resources,palette,identity,camera,identity,clipping,false,
                RenderBackend::SparsePreview,false,false,0u,nullptr,false,0u,false,nullptr,false,false,nullptr,false,&guides,false);
            if(rendered&&!resources.last_render_provisional)break;
            check(std::chrono::steady_clock::now()<deadline,"exact Page-only Scene frame timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(!resources.last_render_compact_display,"disabled compact display cannot certify Page frame");
        // A correct first image can still hide a failed query allocation on Intel.
        // Feedback may be pending here, but every planned segment must have ended.
        const auto& probe = resources.hierarchy_lookup_fault_query;
        check(resources.render_timer_supported && probe.id != 0u && !probe.active &&
              probe.segments_ended == probe.segment_count && resources.hierarchy_lookup_fault_count == 0u,
              "timed Page draw must submit the complete lookup probe without a query fault");
        return std::make_pair(target.pixels(),target.depths());
    };
    const auto expected=draw(oracle), actual=draw(dst);
    check(actual.first==expected.first && actual.second==expected.second,
        "Page-only moved Scene frame must match independently staged Page color and depth");
    size_t default_pixels=0u,paint_pixels=0u,covered=0u;
    for(size_t i=0;i<actual.second.size();++i) {
        if(actual.second[i]>=1.f)continue;++covered;
        const auto r=actual.first[i*4],g=actual.first[i*4+1],b=actual.first[i*4+2];
        if(std::abs(int(r)-int(g))<=3 && std::abs(int(g)-int(b))<=3)++default_pixels;
        else ++paint_pixels;
    }
    check(default_pixels>20u && paint_pixels>100u,"exact Scene must retain implicit source body and painted surface");
    check(owner->current()==value && !owner->current()->cpu_backed(),"Scene transfer/render cannot create CPU Store authority");
    std::cout<<"PASS indexed_page_scene_without_compact exact_rgba_depth=1 default_pixels="<<default_pixels
        <<" painted_pixels="<<paint_pixels<<" covered_pixels="<<covered<<" same_gl_names=1 cpu_store_materialized=0\n";
    renderer.release_mesh_resources(oracle);renderer.release_mesh_resources(dst);renderer.release_mesh_resources(src);
    gpu_paint_release_compact_display_transfer(transfer);oracle_residency->release();residency->release();
    check(glGetError()==GL_NO_ERROR,"Page-only handoff final GL error");
}

// Actual eligible geometry, not a forged source count or a lowered cache threshold.
void exercise_n1_cached_color(GLuint work,GLuint publish_program) {
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(20);
    constexpr uint32_t columns=1000u,rows=500u,facets=columns*rows*2u;
    indexed_triangle_set its;
    its.vertices.reserve((columns+1u)*(rows+1u));its.indices.reserve(facets);
    for(uint32_t y=0u;y<=rows;++y)for(uint32_t x=0u;x<=columns;++x)
        its.vertices.emplace_back(-.8f+1.6f*float(x)/columns,-.8f+1.6f*float(y)/rows,.1f);
    for(uint32_t y=0u;y<rows;++y)for(uint32_t x=0u;x<columns;++x) {
        const int a=int(y*(columns+1u)+x),b=a+1,c=a+int(columns+1u),d=c+1;
        its.indices.emplace_back(a,b,d);its.indices.emplace_back(a,d,c);
    }
    const TriangleMesh mesh(std::move(its));
    check(mesh.facets_count()==facets && mesh.its.vertices.size()==501501u,"actual nondegenerate grid dimensions");
    auto origin=CanonicalPageSource::create_default(facets,SurfacePaintState::Unpainted);
    auto owner=std::make_shared<GpuPaintCanonicalStoreOwner>();GpuPaintCanonicalStoreShadowReport shadow;
    check(origin && owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
        origin,{1u,1u,1u,0u}),8u,shadow)==GpuPaintCanonicalStoreShadowStatus::Seeded,"N1 grid Page seed");
    GpuPaintArchiveInput input;input.base_page_capacity=origin->source_page_capacity;
    input.facets.reserve(facets);input.roots.reserve(facets);
    for(uint32_t f=0u;f<facets;++f) {input.facets.push_back(f);input.roots.push_back(uniform(1u));}
    auto archive=GpuPaintWorkingPageArchive::prepare(origin,facets,input.base_page_capacity,{input});
    auto receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
    check(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
        archive,{1u,1u,2u,1u},facets,SurfacePaintState::Unpainted,1u,7u,origin->page_semantic_tree->identity,
        GpuPaintCanonicalPageAuthorityOperation::Brush,*receipt)==GpuPaintTerminalPageCandidateStatus::Prepared,"N1 grid Uniform receipt");
    const auto retention=owner->preflight_page_publication(receipt,receipt->revision(),receipt->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken token;
    check(owner->publish_terminal_page_transaction(receipt,receipt->revision(),receipt->page_semantic_identity(),8u,
        retention,token,shadow)==GpuPaintCanonicalStoreShadowStatus::Published && owner->commit_page_publication(token),"N1 grid publication");
    const auto value=owner->current();const auto baseline=owner->current_page_baseline();
    auto residency=stage(owner,work,publish_program);
    GpuPaintRenderer renderer;GpuPaintMeshResources resources;
    bool cleanup_complete=false,cleanup_probe_caught=false;
    GLuint retired_root_buffer=0u,retired_detail_buffer=0u;
    struct ExpectedCleanupProbe {};
    struct FixtureCleanup {
        GpuPaintRenderer& renderer;GpuPaintMeshResources& resources;
        GpuPaintPagedStoreResidency& residency;bool& complete;
        HGLRC context=wglGetCurrentContext();
        ~FixtureCleanup() noexcept {
            if(wglGetCurrentContext()!=context) return;
            bool released=true;
            try { renderer.release_mesh_resources(resources); } catch(...) { released=false; }
            if(!residency.release()) released=false;
            complete=released;
        }
    };
    try {
    FixtureCleanup cleanup{renderer,resources,*residency,cleanup_complete};
    renderer.init_committed_scene_indexed_resources(resources,0,mesh,1u,1u);
    resources.paged_store_residency=residency;resources.canonical_frame_cache_scope_isolated=true;
    Target target;auto* shader=wxGetApp().get_shader("gpu_paint_gouraud");check(shader!=nullptr,"N1 cache shader");
    Transform3d identity=Transform3d::Identity();const std::array<float,4> clipping{{0.f,0.f,0.f,1.f}};
    GpuPaintIndexedBodyGuides guides;guides.z_range={{-100.f,100.f}};
    const std::vector<ColorRGBA> palette{{.8f,.8f,.8f,1.f},{.2f,.8f,.3f,1.f}};
    GpuPaintRenderBinding binding;
    binding.consumer=GpuPaintRenderConsumer::Painter; // Renderer protocol only, not a GUI receipt.
    check(!binding.valid(),"incomplete Painter binding must remain invalid");
    binding.canvas=uint64_t(reinterpret_cast<uintptr_t>(&target));binding.context=uint64_t(reinterpret_cast<uintptr_t>(wglGetCurrentContext()));
    binding.project=binding.object=binding.volume=binding.instance_id=1u;binding.instance=0;
    binding.geometry_owner=uint64_t(reinterpret_cast<uintptr_t>(&mesh));binding.facets=facets;binding.vertices=mesh.its.vertices.size();
    binding.page=gpu_paint_render_page_scalars(baseline,1u,1u);binding.page_route=GpuPaintRenderPageRoute::Published;
    binding.annotation_id=binding.live_annotation_timestamp=binding.published_annotation_timestamp=1u;binding.lease_current=true;
    const auto draw=[&](const GpuPaintRenderBinding* actual, uint32_t background=0u) {
        target.clear();
        if (background != 0u) {
            glClearColor(.2f,.3f,.4f,1.f);glClear(GL_COLOR_BUFFER_BIT);
        }
        glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LESS);glDepthMask(GL_TRUE);
        shader->start_using();shader->set_uniform("z_range",guides.z_range);shader->set_uniform("clipping_plane",clipping);
        shader->set_uniform("gpu_height_preview_enabled",false);shader->set_uniform("slope.actived",false);
        const auto before=GlState::get();GpuPaintRenderObservation result;
        const bool rendered=renderer.render_mesh(resources,palette,identity,identity,identity,clipping,false,
            RenderBackend::SparsePreview,false,false,0u,nullptr,false,0u,false,nullptr,false,false,nullptr,false,&guides,false,
            actual,&result,background);
        check(GlState::get()==before,"N1 metadata changes GL state");shader->stop_using();
        check(std::chrono::steady_clock::now()<deadline,"N1 real cache fixture deadline");
        return std::make_pair(rendered,result);
    };
    // Prepare the real exact Page before any color capture. An unproved
    // fallback image may remain a legal cache hit and must never acquire a
    // certificate from a candidate which became ready after its capture.
    GpuPaintSceneCompactStatus prepared;
    do {
        check(std::chrono::steady_clock::now()<deadline,"N1 exact prewarm deadline");
        const char* reason=nullptr;
        prepared=renderer.prepare_committed_scene_compact_display(resources,palette,true,&reason);
        if(prepared==GpuPaintSceneCompactStatus::Unsupported)
            throw std::runtime_error(std::string("N1 exact prewarm unsupported: ")+(reason?reason:"unknown"));
        if(prepared==GpuPaintSceneCompactStatus::Pending)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while(prepared==GpuPaintSceneCompactStatus::Pending);
    check(prepared==GpuPaintSceneCompactStatus::Ready &&
        renderer.has_exact_ready_compact_display(resources,baseline) &&
        resources.hover_frame_cache_capture_count==0u && !resources.hover_frame_cache_valid &&
        !resources.color_certificate(),"exact prewarm cannot create a color producer");
    const auto first=draw(&binding);const auto fresh=first.second;
    check(first.first && fresh.producer.available && resources.color_certificate() &&
        resources.color_certificate()->available,"first ready compact draw must capture its own producer");
    check(fresh.operation==GpuPaintRenderOperation::FreshCompactIndexed && fresh.current_new_indexed_draw &&
        !fresh.producer_inherited && fresh.producer.G==0u && fresh.producer.S==0u &&
        fresh.producer.uniform_roots==facets,"actual all-Uniform G0 producer, not strict scale");
    const auto expected_pixels=target.pixels();const auto expected_depth=target.depths();
    const auto sealed=*resources.color_certificate();
    // The detached producer publishes ready before retiring its local scratch.
    // Wait only for its existing shared lease to retire before exact global-ledger deltas.
    while(resources.root_display_projection.use_count()!=1u) {
        check(std::chrono::steady_clock::now()<deadline,"N1 producer scratch retirement deadline");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auto& ledger=surface_paint_host_memory();
    const auto charged=resources.hover_frame_cache_color_certificate.capacity()*sizeof(GpuPaintCachedColorCertificate)+32u;
    const auto before_clear=ledger.stats().used_bytes;
    {
        SurfacePaintHostMemoryScope unrelated(0u);
        resources.clear_color_certificate();
        check(unrelated.valid && unrelated.used_bytes==0u && ledger.stats().used_bytes+charged==before_clear,
            "external certificate release must not corrupt an unrelated private scope");
        check(!resources.store_color_certificate(sealed) && unrelated.valid && unrelated.used_bytes==0u,
            "certificate cannot borrow a production private scope");
    }
    const auto normal_limit=ledger.stats().limit_bytes,used_without_certificate=ledger.stats().used_bytes;
    struct RestoreHostLimit { SurfacePaintHostMemory& ledger;uint64_t limit;
        ~RestoreHostLimit(){ledger.set_limit(limit);} } restore_host_limit{ledger,normal_limit};
    ledger.set_limit(used_without_certificate);
    check(!resources.store_color_certificate(sealed) && ledger.stats().used_bytes==used_without_certificate,
        "optional certificate actual allocator must respect the hard Host ledger");
    ledger.set_limit(normal_limit); // No production render executes under the temporary denial limit.
    const auto quota_miss=draw(&binding);
    check(quota_miss.first && !quota_miss.second.producer.available && target.pixels()==expected_pixels &&
        target.depths()==expected_depth,"missing quota certificate cannot change legal cached painting");
    check(resources.store_color_certificate(sealed),"restore exact retained same-image POD after quota negative");
    auto restored=draw(&binding);
    check(restored.first && restored.second.operation==GpuPaintRenderOperation::CheckedCacheRestore &&
        restored.second.producer.available && restored.second.producer_inherited && !restored.second.current_new_indexed_draw &&
        restored.second.cache.capture_count==sealed.capture_count && restored.second.cache.signature==sealed.signature &&
        restored.second.producer.binding.same_value(sealed.producer.binding) && restored.second.producer.G==0u &&
        target.pixels()==expected_pixels && target.depths()==expected_depth,"actual same-image cache restore retains original producer");
    // A non-consumed candidate is a negative tripwire, never evidence for its invented count.
    const auto actual_candidate=resources.root_display_projection;
    auto unused=std::make_shared<GpuPaintRootDisplayProjection>();unused->archive=actual_candidate->archive;
    unused->publication_serial=actual_candidate->publication_serial;unused->working_revision=actual_candidate->working_revision;
    unused->logical_hash=actual_candidate->logical_hash;unused->compact_dedup_physical_groups=67108865u;
    resources.root_display_projection=unused;
    restored=draw(&binding);
    check(restored.first && restored.second.producer_inherited && restored.second.producer.G==0u &&
        restored.second.cache.capture_count==sealed.capture_count,"unused prewarm candidate cannot replace consumed image producer");
    resources.root_display_projection=actual_candidate;
    auto wrong=binding;++wrong.instance_id;
    const auto mismatched=draw(&wrong),missing=draw(nullptr);
    check(mismatched.first && !mismatched.second.producer.available && missing.first && !missing.second.producer.available &&
        resources.hover_frame_cache_valid && (resources.color_certificate() && resources.color_certificate()->available),
        "missing or replaced instance certificate cannot change legal cached painting");
    // Only a real GUI run can prove that PainterIntegration supplied the
    // actual target/context/lease; this fixture checks the renderer protocol.
    check(sealed.producer.binding.consumer==GpuPaintRenderConsumer::Painter &&
        fresh.producer.binding.consumer==GpuPaintRenderConsumer::Painter,
        "actual cache must retain the original Painter consumer tag");
    auto wrong_consumer=binding;wrong_consumer.consumer=GpuPaintRenderConsumer::Scene;
    auto unknown_consumer=binding;unknown_consumer.consumer=static_cast<GpuPaintRenderConsumer>(255u);
    check(!unknown_consumer.valid() && !binding.same_value(wrong_consumer),
        "unknown consumer is invalid and Scene cannot equal Painter");
    auto wrong_context=binding;++wrong_context.context;
    for(const auto* foreign:{&wrong_consumer,&wrong_context}) {
        const auto attempt=draw(foreign);
        const auto& observed=attempt.second;
        // A legal fresh fallback is allowed; inherited foreign color is not.
        check(attempt.first && (!observed.producer.available ||
            (observed.operation==GpuPaintRenderOperation::FreshCompactIndexed &&
             observed.current_new_indexed_draw && !observed.producer_inherited &&
             observed.producer.binding.same_value(*foreign))),
            "foreign consumer/context cannot inherit the original cache producer");
        check(target.pixels()==expected_pixels && target.depths()==expected_depth,
            "foreign certificate rejection cannot change legal cached painting");
    }
    // Full-frame cache pixels include the canvas background, not just the model.
    check(draw(&binding).first,"same-background precondition");
    const auto old_signature=resources.hover_frame_cache_signature;
    check(draw(&binding,1u).first,"changed-background draw");
    const auto changed_background=target.pixels();size_t background_pixels=0u;
    for (size_t i=0;i<expected_depth.size();++i) if(expected_depth[i]==1.f) {
        ++background_pixels;
        check(changed_background[i*4u]==51u &&
            std::abs(int(changed_background[i*4u+1u])-77)<=1 &&
            changed_background[i*4u+2u]==102u,
            "background change must not restore old full-frame pixels");
    }
    check(background_pixels>100u && resources.hover_frame_cache_signature!=old_signature,
        "background must bind actual cache capture and reuse");
    // Same view and palette after a filament remap must force one fresh draw,
    // retaining both the canonical Page and allocated framebuffer storage.
    check(draw(&binding).first && resources.hover_frame_cache_valid && resources.color_certificate(),
        "remap needs a live cached frame");
    const auto storage=resources.hover_frame_cache_fbo;
    const auto captures=resources.hover_frame_cache_capture_count;
    const auto remap_state=GlState::get();
    resources.pending_color_cache.valid=true;
    gpu_paint_invalidate_remap_display_cache(resources);
    check(!resources.hover_frame_cache_valid && !resources.pending_color_cache.valid &&
        !resources.color_certificate() && resources.hover_frame_cache_fbo==storage &&
        glIsFramebuffer(storage) && GlState::get()==remap_state && owner->current()==value,
        "remap invalidates display only");
    const auto remapped=draw(&binding);
    check(remapped.first && remapped.second.current_new_indexed_draw && !remapped.second.producer_inherited &&
        resources.hover_frame_cache_capture_count==captures+1u && target.pixels()==expected_pixels &&
        target.depths()==expected_depth,"remap must redraw the complete model at unchanged zoom");
    const auto reused=draw(&binding);
    check(reused.first && reused.second.operation==GpuPaintRenderOperation::CheckedCacheRestore &&
        target.pixels()==expected_pixels && target.depths()==expected_depth,"remap permits subsequent reuse");

    // Keep all object names valid but break the cached framebuffer, forcing
    // an actual failed restore. No camera change should be needed for recovery.
    glBindFramebuffer(GL_FRAMEBUFFER,resources.hover_frame_cache_fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_RENDERBUFFER,0u);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_RENDERBUFFER,0u);
    check(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE && glGetError()==GL_NO_ERROR,
        "failed restore needs an incomplete framebuffer");
    const auto recovery=draw(&binding);
    check(recovery.first && recovery.second.current_new_indexed_draw && !recovery.second.producer_inherited &&
        !resources.hover_frame_cache_valid && !resources.color_certificate() &&
        target.pixels()==expected_pixels && target.depths()==expected_depth && glGetError()==GL_NO_ERROR,
        "failed restore must redraw real color and depth immediately");
    glBindFramebuffer(GL_FRAMEBUFFER,resources.hover_frame_cache_fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_RENDERBUFFER,resources.hover_frame_cache_color_renderbuffer);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_RENDERBUFFER,resources.hover_frame_cache_depth_stencil_renderbuffer);
    check(draw(&binding).first && resources.hover_frame_cache_valid && resources.color_certificate(),
        "ready storage permits fresh capture after a failed transfer");

    // A clean blit cannot certify pixels from a draw with an outstanding error.
    target.clear();
    const auto prior_error_state=GlState::get();
    const auto before_rejection=resources.hover_frame_cache_capture_count;
    glEnable(0xffffffffu); // GL_INVALID_ENUM, no state change.
    renderer.capture_stable_frame_after_legacy_mesh(resources,palette,identity,identity,identity,
        clipping,false,RenderBackend::SparsePreview,false);
    check(!resources.hover_frame_cache_valid && !resources.color_certificate() &&
        resources.hover_frame_cache_capture_count==before_rejection && GlState::get()==prior_error_state &&
        glGetError()==GL_NO_ERROR,"a prior GL error must reject capture and preserve bindings");

    // The existing legacy capture entry really overwrites the same color attachment.
    target.clear();renderer.capture_stable_frame_after_legacy_mesh(resources,palette,identity,identity,identity,
        clipping,false,RenderBackend::SparsePreview,false);
    check(resources.hover_frame_cache_valid && resources.hover_frame_cache_legacy_baseline &&
        !(resources.color_certificate() && resources.color_certificate()->available),"unproved color overwrite clears compact certificate");
    // Incomplete source FBO produces an actual failed transfer, not a caller failure bit.
    GLuint incomplete=0u;glGenFramebuffers(1,&incomplete);glBindFramebuffer(GL_FRAMEBUFFER,incomplete);
    const auto failed_transfer_state=GlState::get();
    renderer.capture_stable_frame_after_legacy_mesh(resources,palette,identity,identity,identity,
        clipping,false,RenderBackend::SparsePreview,false);
    check(!resources.hover_frame_cache_valid && !(resources.color_certificate() && resources.color_certificate()->available) &&
        GlState::get()==failed_transfer_state,"actual failed cache transfer clears certificate and restores GL state");
    glBindFramebuffer(GL_FRAMEBUFFER,0u);glDeleteFramebuffers(1,&incomplete);
    check(owner->current()==value && !owner->current()->cpu_backed(),"N1 telemetry changed paint authority");
    retired_root_buffer=resources.root_display_buffer;
    retired_detail_buffer=resources.hierarchy_lookup_fault_query.detail_buffer;
    check(retired_root_buffer!=0u,"N1 cleanup probe requires the actual root upload");
    throw ExpectedCleanupProbe{}; // Exercise the same guard used by assertion failures.
    } catch(const ExpectedCleanupProbe&) { cleanup_probe_caught=true; }
    check(cleanup_probe_caught && cleanup_complete && !resources.color_certificate() &&
        resources.root_display_buffer==0u && resources.hierarchy_lookup_fault_query.detail_buffer==0u &&
        !resources.paged_store_residency && residency->status()==GpuPaintPagedStoreResidencyStatus::Empty &&
        glIsBuffer(retired_root_buffer)==GL_FALSE &&
        (retired_detail_buffer==0u || glIsBuffer(retired_detail_buffer)==GL_FALSE) &&
        glGetError()==GL_NO_ERROR,"N1 exception-path cache cleanup");
    check(std::chrono::steady_clock::now()<deadline,"N1 fixture deadline includes cleanup");
    std::cout<<"PASS n1_cached_color_producer actual_grid_facets=1000000 uniform_G=0 shared_S=0 natural_capture_restore=1 unused_candidate_rejected=1 mismatched_instance_rejected=1 unproved_color_rejected=1 transfer_failure_rejected=1 prior_error_rejected=1 remap_redraw=1 restore_redraw=1 host_quota_rejected=1 foreign_scope_preserved=1 strict_scale=0"
        <<" sizeof_binding="<<sizeof(GpuPaintRenderBinding)<<" sizeof_producer="<<sizeof(GpuPaintRenderProducerCertificate)
        <<" sizeof_certificate="<<sizeof(GpuPaintCachedColorCertificate)<<" sizeof_observation="<<sizeof(GpuPaintRenderObservation)
        <<" sizeof_certificate_vector="<<sizeof(resources.hover_frame_cache_color_certificate)
        <<" prewarm_before_capture=1 exception_cleanup=1 painter_consumer_binding=1 foreign_context_rejected=1"<<'\n';
}

// Actual renderer/shader protocol regression. The hidden native fixture has no
// Plater/GLCanvas; the full GUI save case separately proves offscreen admission,
// no Scene ACK side effects, serialization and reload. This test never claims
// that setting a shader uniform is a lease or a complete thumbnail by itself.
void exercise_thumbnail_shader_contract(GLuint work, GLuint publish_program) {
    indexed_triangle_set its;
    its.vertices={{-.60f,-.60f,.10f},{.60f,-.60f,.10f},{.60f,.60f,.10f},{-.60f,.60f,.10f},
                  {-.60f,-.60f,1.30f},{.60f,-.60f,1.30f},{.60f,.60f,1.30f},{-.60f,.60f,1.30f}};
    its.indices={{0,2,1},{0,3,2},{4,5,6},{4,6,7},{0,1,5},{0,5,4},
                 {1,2,6},{1,6,5},{2,3,7},{2,7,6},{3,0,4},{3,4,7}};
    const TriangleMesh mesh(its);
    constexpr uint32_t facets=12u;
    auto origin=CanonicalPageSource::create_default(facets,SurfacePaintState::Unpainted);
    auto owner=std::make_shared<GpuPaintCanonicalStoreOwner>();GpuPaintCanonicalStoreShadowReport shadow;
    check(origin && owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
        origin,{1u,1u,1u,0u}),8u,shadow)==GpuPaintCanonicalStoreShadowStatus::Seeded,"thumbnail Page seed");
    GpuPaintArchiveInput input;input.base_page_capacity=origin->source_page_capacity;
    for(uint32_t facet=0u;facet<facets;facet+=2u) {
        const auto slot=input.base_page_capacity+uint32_t(input.pages.size());
        input.facets.push_back(facet);input.roots.push_back({255u,3u,slot,7u});
        GpuPaintArchivePage page{};
        for(uint32_t child=0u;child<4u;++child) {
            const auto node=uniform(child==3u?0u:child+1u);
            std::copy(node.begin(),node.end(),page.begin()+child*4u);
        }
        page[16]=UINT32_MAX;page[17]=7u;page[18]=3u;input.pages.push_back(page);
    }
    auto archive=GpuPaintWorkingPageArchive::prepare(origin,facets,input.base_page_capacity,{input});
    auto receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
    check(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
        archive,{1u,1u,2u,1u},facets,SurfacePaintState::Unpainted,1u,7u,origin->page_semantic_tree->identity,
        GpuPaintCanonicalPageAuthorityOperation::Brush,*receipt)==GpuPaintTerminalPageCandidateStatus::Prepared,
        "thumbnail exact mixed/default Page");
    const auto retention=owner->preflight_page_publication(receipt,receipt->revision(),receipt->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;
    check(owner->publish_terminal_page_transaction(receipt,receipt->revision(),receipt->page_semantic_identity(),8u,
        retention,transaction,shadow)==GpuPaintCanonicalStoreShadowStatus::Published && owner->commit_page_publication(transaction),
        "thumbnail exact Page publication");
    const auto value=owner->current();const auto baseline=owner->current_page_baseline();
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
    SurfacePaintSparseStructuralIdentity encoded_identity;GpuPaintPageCompatibilityArtifactReport encoded_report;
    GpuPaintPageCompatibilityArtifactOptions encode_options;encode_options.retain_artifacts=false;
    check(receipt->materialize_compatibility_data(SurfacePaintCompatibilityBudget::unlimited(),encoded,
        encoded_identity,encoded_report,nullptr,nullptr,encode_options),"thumbnail exact legacy annotation");
    // The reference is the old production CPU deserialize -> colored indexed
    // meshes -> GLModel -> thumbnail shader path, restricted to a tiny cube.
    TriangleSelector selector(mesh);selector.deserialize(encoded->data(),false);
    std::array<GLModel,4u> legacy;
    for(uint32_t state=0u;state<legacy.size();++state) {
        const auto facets_for_state=selector.get_facets(static_cast<EnforcerBlockerType>(state));
        check(!facets_for_state.indices.empty(),"thumbnail reference must contain all material states");
        legacy[state].init_from(facets_for_state);
    }
    GLModel source_depth_model;
    source_depth_model.init_from(its);
    GpuPaintRenderer renderer;GpuPaintMeshResources resources;
    auto residency=stage(owner,work,publish_program);
    renderer.init_committed_scene_indexed_resources(resources,0,mesh,1u,1u);
    resources.paged_store_residency=residency;
    auto* paint=wxGetApp().get_shader("gpu_paint_gouraud");
    auto* body=wxGetApp().get_shader("gpu_paint_source_body");
    auto* thumbnail=wxGetApp().get_shader("thumbnail");
    check(paint && body && thumbnail,"actual thumbnail and Page shader registry");
    Target target;
    const Transform3d world=Transform3d::Identity();
    Transform3d projection=Transform3d::Identity();
    projection.linear()(0,0)=1.20;projection.linear()(1,1)=1.20;projection.linear()(2,2)=-.05;
    const std::array<float,4u> clipping{{0.f,0.f,0.f,1.f}};
    GpuPaintIndexedBodyGuides guides;guides.z_range={{0.f,100.f}};
    // Default material belongs to extruder 4, not extruder 1: its no-light
    // alpha must be 252/255. Material1/2/3 use 255/254/253 respectively.
    const std::vector<ColorRGBA> colors{{.55f,.55f,.55f,1.f},{.15f,.85f,.20f,1.f},
        {.95f,.55f,.15f,1.f},{.75f,.20f,.85f,1.f}};
    const auto mode=[&](int value) {
        for(auto* shader:{paint,body}) {
            shader->start_using();shader->set_uniform("gpu_paint_thumbnail_mode",value);
            shader->stop_using();
        }
    };
    struct ResetMode { GLShaderProgram* paint;GLShaderProgram* body;~ResetMode() {
        for(auto* shader:{paint,body}) {shader->start_using();shader->set_uniform("gpu_paint_thumbnail_mode",0);
            shader->stop_using();}
    }} reset_mode{paint,body};
    using Image=std::pair<std::vector<uint8_t>,std::vector<float>>;
    const auto draw_reference=[&](const Transform3d& view,const std::vector<ColorRGBA>& palette,bool unlit) {
        target.clear();glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LESS);glDepthMask(GL_TRUE);
        thumbnail->start_using();thumbnail->set_uniform("volume_world_matrix",world);
        thumbnail->set_uniform("view_model_matrix",view);thumbnail->set_uniform("projection_matrix",projection);
        thumbnail->set_uniform("view_normal_matrix",Matrix3d(view.linear()));
        thumbnail->set_uniform("ban_light",unlit);thumbnail->set_uniform("emission_factor",.1f);
        thumbnail->set_uniform("layersCount",0);
        for(uint32_t state=0u;state<legacy.size();++state) {legacy[state].set_color(palette[state]);legacy[state].render();}
        thumbnail->stop_using();return Image{target.pixels(),target.depths()};
    };
    // Independent depth-only oracle: original, unsplit source ITS rendered
    // through the existing GLModel and legacy thumbnail shader. Page rendering
    // intentionally owns source depth, not the CPU paint tessellation's depth.
    const auto draw_source_depth=[&](const Transform3d& view) {
        target.clear();glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LESS);glDepthMask(GL_TRUE);
        thumbnail->start_using();thumbnail->set_uniform("volume_world_matrix",world);
        thumbnail->set_uniform("view_model_matrix",view);thumbnail->set_uniform("projection_matrix",projection);
        thumbnail->set_uniform("view_normal_matrix",Matrix3d(view.linear()));
        thumbnail->set_uniform("ban_light",false);thumbnail->set_uniform("emission_factor",.1f);
        thumbnail->set_uniform("layersCount",0);source_depth_model.set_color(ColorRGBA(.5f,.5f,.5f,1.f));
        source_depth_model.render();thumbnail->stop_using();return target.depths();
    };
    // Fixture IDs are not a GUI receipt; mesh/Page/context are actual.
    GpuPaintRenderBinding n1_binding;
    n1_binding.canvas=uint64_t(reinterpret_cast<uintptr_t>(&target));
    n1_binding.context=uint64_t(reinterpret_cast<uintptr_t>(wglGetCurrentContext()));
    n1_binding.project=n1_binding.object=n1_binding.volume=n1_binding.instance_id=1u;
    n1_binding.instance=0;
    n1_binding.geometry_owner=uint64_t(reinterpret_cast<uintptr_t>(&mesh));
    n1_binding.facets=mesh.facets_count(); n1_binding.vertices=mesh.its.vertices.size();
    n1_binding.page=gpu_paint_render_page_scalars(baseline,1u,1u);
    n1_binding.page_route=GpuPaintRenderPageRoute::Published;
    n1_binding.annotation_id=n1_binding.live_annotation_timestamp=n1_binding.published_annotation_timestamp=1u;
    n1_binding.lease_current=true;
    bool n1_fresh_seen=false;
    const auto draw_page=[&](const Transform3d& view,const std::vector<ColorRGBA>& palette,int display_mode) {
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(20);
        for(;;) {
            target.clear();glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LESS);glDepthMask(GL_TRUE);
            mode(display_mode);paint->start_using();paint->set_uniform("z_range",guides.z_range);
            paint->set_uniform("clipping_plane",clipping);paint->set_uniform("gpu_height_preview_enabled",false);
            paint->set_uniform("slope.actived",false);
            const auto before=GlState::get();
            GpuPaintRenderObservation n1;
            const bool drawn=renderer.render_mesh(resources,palette,world,view,projection,clipping,false,
                RenderBackend::SparsePreview,false,false,0u,nullptr,false,0u,false,nullptr,false,false,nullptr,false,&guides,false,
                &n1_binding,&n1);
            if(drawn && resources.last_render_compact_display) {
                check(n1.operation==GpuPaintRenderOperation::FreshCompactIndexed && n1.producer.available &&
                    n1.current_new_indexed_draw && !n1.producer_inherited,"actual compact fresh producer is available");
                check(resources.root_display_projection &&
                    n1.producer.G==resources.root_display_projection->compact_dedup_physical_groups &&
                    n1.producer.S==resources.root_display_projection->coverage.groups &&
                    n1.producer.uploaded_group_bytes==n1.producer.S*16u &&
                    n1.producer.source_roots==facets,"actual producer preserves physical G vs uploaded shared S");
                check(n1.producer.binding.same_value(n1_binding) && n1.producer.archive_owner &&
                    n1.producer.semantic_tree_owner && n1.producer.coverage_verified &&
                    n1.producer.lookup_fault_free,"actual producer binds exact consumed Page and source");
                n1_fresh_seen=true;
            }
            check(GlState::get()==before,"thumbnail native draw changed framebuffer/viewport/depth/bindings");
            std::vector<float> observed(Target::width*Target::height);
            GpuPaintTestDepthReadback observation;
            check(gpu_paint_test_read_frame(observed.data(),nullptr,observed.size(),Target::width,Target::height,observation),
                "production Page render direct depth observer");
            check(GlState::get()==before,"production Page depth observation changes GL state");
            paint->stop_using();
            if(drawn&&!resources.last_render_provisional)break;
            check(std::chrono::steady_clock::now()<deadline,"thumbnail requires exact complete Page, never provisional success");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return Image{target.pixels(),target.depths()};
    };
    const auto host_limit=surface_paint_host_memory().stats().limit_bytes;
    const auto gpu_limit=residency->staged_budget_bytes();
    for(unsigned camera=0u;camera<4u;++camera) {
        Transform3d view=Transform3d::Identity();
        if(camera==1u)view.rotate(Eigen::AngleAxisd(.5*3.14159265358979323846,Vec3d::UnitY()));
        if(camera==2u)view.rotate(Eigen::AngleAxisd(.5*3.14159265358979323846,Vec3d::UnitX()));
        if(camera==3u) {view.rotate(Eigen::AngleAxisd(.20,Vec3d::UnitY()));view.rotate(Eigen::AngleAxisd(.15,Vec3d::UnitX()));}
        view.translation()=-view.linear()*Vec3d(0.,0.,.70)+Vec3d(0.,0.,-10.);
        const auto ordinary_before=draw_page(view,colors,0);
        Image lit_reference;
        for(unsigned unlit=0u;unlit<2u;++unlit) {
            auto palette=colors;
            if(unlit)for(uint32_t state=0u;state<palette.size();++state)
                palette[state][3]=float(255u-(state?state-1u:3u))/255.f;
            const GLboolean incoming_offset=glIsEnabled(GL_POLYGON_OFFSET_FILL);
            GLfloat offset_factor=0.f,offset_units=0.f;
            glGetFloatv(GL_POLYGON_OFFSET_FACTOR,&offset_factor);glGetFloatv(GL_POLYGON_OFFSET_UNITS,&offset_units);
            const auto expected=draw_reference(view,palette,unlit!=0u);
            const auto source_depth=draw_source_depth(view);
            const auto actual=draw_page(view,palette,unlit?2:1);
            if(!unlit)lit_reference=expected;
            size_t diffuse_pixels=0u;
            size_t inner=0u,source_pixels=0u,default_pixels=0u,paint_pixels=0u,bad_color=0u,bad_depth=0u,missing_source=0u;
            size_t extra_geometry=0u,legacy_missing_source=0u,legacy_extra_geometry=0u;
            size_t gpu_subdiv_bad_depth=0u,subdiv_source_bad_depth=0u,mode0_bad_depth=0u,first_bad_depth=SIZE_MAX;
            double maximum_depth_error=0.,maximum_source_depth_error=0.,maximum_subdiv_source_depth_error=0.;
            std::array<size_t,4u> materials{};unsigned maximum=0u;
            for(int y=0;y<Target::height;++y)for(int x=0;x<Target::width;++x) {
                const size_t i=size_t(y)*Target::width+size_t(x);
                const bool source_covered=source_depth[i]<1.f;
                const bool legacy_covered=expected.second[i]<1.f;
                const bool actual_covered=actual.second[i]<1.f;
                // Check every original source sample, including silhouettes and
                // paint boundaries. A hole in the CPU color oracle must never
                // remove a source pixel from the GPU geometry/depth assertion.
                if(!source_covered) {
                    if(actual_covered)++extra_geometry;
                    if(legacy_covered)++legacy_extra_geometry;
                    continue;
                }
                ++source_pixels;
                if(!actual_covered)++missing_source;
                if(!legacy_covered)++legacy_missing_source;
                const double source_error=std::abs(double(actual.second[i])-double(source_depth[i]));
                maximum_source_depth_error=std::max(maximum_source_depth_error,source_error);
                if(source_error>2.e-6)++bad_depth;
                if(std::abs(double(actual.second[i])-double(ordinary_before.second[i]))>2.e-6)++mode0_bad_depth;
                if(legacy_covered) {
                    const double depth_error=std::abs(double(actual.second[i])-double(expected.second[i]));
                    const double subdiv_source_error=std::abs(double(expected.second[i])-double(source_depth[i]));
                    maximum_depth_error=std::max(maximum_depth_error,depth_error);
                    maximum_subdiv_source_depth_error=std::max(maximum_subdiv_source_depth_error,subdiv_source_error);
                    if(depth_error>2.e-6) {++gpu_subdiv_bad_depth;if(first_bad_depth==SIZE_MAX)first_bad_depth=i;}
                    if(subdiv_source_error>2.e-6)++subdiv_source_bad_depth;
                }
                // Color has a separate oracle: the old CPU paint tessellation.
                // Erode only its color comparison by one pixel to exclude color
                // and triangle-silhouette edge ownership. Geometry above is not
                // restricted by this mask, nor by legacy_covered.
                if(!legacy_covered||x==0||y==0||x==Target::width-1||y==Target::height-1)continue;
                bool interior=true;
                for(int dy=-1;dy<=1;++dy)for(int dx=-1;dx<=1;++dx) {
                    const size_t j=size_t(y+dy)*Target::width+size_t(x+dx);
                    interior=interior&&expected.second[j]<1.f;
                    for(unsigned c=0u;c<4u;++c)interior=interior&&std::abs(int(expected.first[j*4u+c])-int(expected.first[i*4u+c]))<=1;
                }
                if(!interior)continue;++inner;
                for(unsigned c=0u;c<4u;++c) {
                    const unsigned difference=unsigned(std::abs(int(actual.first[i*4u+c])-int(expected.first[i*4u+c])));
                    maximum=std::max(maximum,difference);
                    if(difference>(unlit||c==3u?0u:1u))++bad_color;
                }
                if(unlit) {
                    const unsigned alpha=expected.first[i*4u+3u];
                    check(alpha>=252u&&alpha<=255u,"legacy no-light alpha outside material encoding");
                    const unsigned state=alpha==252u?0u:256u-alpha;++materials[state];
                    if(!state)++default_pixels;else ++paint_pixels;
                    const auto strongest=std::max_element(expected.first.begin()+i*4u,expected.first.begin()+i*4u+3u);
                    const auto channel=size_t(strongest-expected.first.begin());
                    if(lit_reference.first[channel]>unsigned(*strongest)*3u/5u)++diffuse_pixels;
                }
            }
            std::cout<<"THUMBNAIL_NATIVE camera="<<camera<<" unlit="<<unlit<<" interior_pixels="<<inner
                <<" source_pixels="<<source_pixels<<" missing_source="<<missing_source<<" extra_geometry="<<extra_geometry
                <<" bad_depth="<<bad_depth<<" bad_rgba="<<bad_color<<" max_channel_difference="<<maximum
                <<" default_pixels="<<default_pixels<<" paint_pixels="<<paint_pixels<<" gpu_mode="<<(unlit?2:1)<<'\n';
            std::cout<<std::setprecision(10)<<"THUMBNAIL_DEPTH_DIAGNOSTIC camera="<<camera<<" unlit="<<unlit
                <<" max_gpu_subdiv_error="<<maximum_depth_error<<" gpu_subdiv_bad="<<gpu_subdiv_bad_depth
                <<" gpu_source_bad="<<bad_depth<<" max_gpu_source_error="<<maximum_source_depth_error
                <<" legacy_missing_source="<<legacy_missing_source<<" legacy_extra_geometry="<<legacy_extra_geometry
                <<" subdiv_source_bad="<<subdiv_source_bad_depth
                <<" max_subdiv_source_error="<<maximum_subdiv_source_depth_error<<" gpu_mode0_bad="<<mode0_bad_depth
                <<" incoming_polygon_offset="<<unsigned(incoming_offset)<<" offset_factor="<<offset_factor<<" offset_units="<<offset_units;
            if(first_bad_depth!=SIZE_MAX) {
                const auto i=first_bad_depth;
                std::cout<<" first_x="<<(i%Target::width)<<" first_y="<<(i/Target::width)
                    <<" first_gpu="<<actual.second[i]<<" first_subdiv="<<expected.second[i]
                    <<" first_source="<<source_depth[i]<<" first_mode0="<<ordinary_before.second[i]
                    <<" first_rgba="<<unsigned(expected.first[i*4u])<<','<<unsigned(expected.first[i*4u+1u])<<','
                    <<unsigned(expected.first[i*4u+2u])<<','<<unsigned(expected.first[i*4u+3u]);
            }
            std::cout<<'\n';
            check(source_pixels>300u&&!missing_source&&!extra_geometry&&!bad_depth&&!mode0_bad_depth,
                "actual Page thumbnail differs from independent original-source geometry/depth");
            check(inner>300u&&!bad_color,"actual Page thumbnail differs from independent legacy subdivided RGBA");
            if(unlit)check(default_pixels>100u&&paint_pixels>100u&&materials[1]>20u&&materials[2]>20u&&materials[3]>20u&&diffuse_pixels>100u,
                "thumbnail fixture must prove nonzero diffuse, complete default body and all three material alpha IDs");
        }
        check(draw_page(view,colors,0)==ordinary_before,"thumbnail mode changed subsequent ordinary Page pixels/depth");
    }
    check(owner->current()==value&&!owner->current()->cpu_backed()&&surface_paint_host_memory().stats().limit_bytes==host_limit&&
        residency->staged_budget_bytes()==gpu_limit&&SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes()<=512ull<<20u,
        "thumbnail changed Page/Store authority or a protected budget");
    check(n1_fresh_seen,"native N1 fresh compact producer was actually reached");
    std::cout<<"PASS n1_scalar_fresh_producer actual_counts=1 exact_page=1 GUI_receipt=0 strict_scale=0\n";
    renderer.release_mesh_resources(resources);residency->release();
    for(auto& model:legacy)model.reset();
    source_depth_model.reset();
    mode(0);check(glGetError()==GL_NO_ERROR,"thumbnail native final GL error");
    std::cout<<"PASS thumbnail renderer/shader protocol: independent legacy lit/unlit RGBA and original-source geometry/depth, four views, base-extruder alpha, default source, mode0 restoration; GUI ACK/lease admission tested separately\n";
}

}
int main(int argc,char** argv) {
    std::cout<<std::unitbuf;bool wx_started=false;
    try {
        check(argc==3,"pass isolated resources directory and isolated app data directory");
        // Refuse initialization if the GUI_App constructor could show an install prompt.
        check(WebView::CheckWebViewRuntime(),"WebView runtime absent: refusing GUI_App initialization");
        std::filesystem::create_directories(argv[2]);Slic3r::set_resources_dir(argv[1]);Slic3r::set_data_dir(argv[2],true);
        HiddenContext context;
        Slic3r::save_main_thread_id();
        int wx_argc=1;char* wx_argv[]={argv[0],nullptr};
        check(wxEntryStart(wx_argc,wx_argv),"wxEntryStart without OnInit");wx_started=true;
        check(wxGetApp().GetTopWindow()==nullptr,"fixture must not create an application frame");
        gpu_paint_initialize_acceleration(false);
        check(wxGetApp().get_opengl_manager().init_gl(false),"real shader registry init without popup");
        check(wxGetApp().get_shader("mm_gouraud") != nullptr, "CPU paint shader unavailable");
        check(!wxGetApp().get_shader("gpu_paint_gouraud") && !wxGetApp().get_shader("gpu_paint_source_body"),
              "CPU startup or lookup compiled GPU paint programs");
        gpu_paint_initialize_acceleration(true);
        for (const char* name : {"gpu_paint_gouraud", "gpu_paint_source_body"}) {
            auto* shader = wxGetApp().get_shader(name);
            check(shader && glIsProgram(shader->get_id()) && wxGetApp().get_shader(name) == shader,
                  "Enabling GPU painting must load and cache both programs without a restart");
        }
        const std::string shaders=std::string(argv[1])+"/shaders/140/surface_paint/";
        const GLuint work=compute(shaders+"gpu_surface_paint_persistent_hierarchy_work.cs");
        const GLuint publish_program=compute(shaders+"gpu_surface_paint_persistent_hierarchy_publish.cs");
        exercise(work,publish_program);exercise_indexed_page_handoff(work,publish_program);
        exercise_thumbnail_shader_contract(work,publish_program);
        exercise_n1_cached_color(work,publish_program);
        exercise_depth_readback();
        exercise_default_msaa_readback();
        glDeleteProgram(publish_program);glDeleteProgram(work);
        wxEntryCleanup();wx_started=false;return 0;
    } catch(const std::exception& e) {
        std::cerr<<"FAIL "<<e.what()<<'\n';
        // Process exits nonzero; no message loop, dump UI, or swallowed failure.
        return 1;
    }
}
