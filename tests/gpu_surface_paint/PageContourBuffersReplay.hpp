#pragma once
#include "slic3r/GUI/GpuSurfacePaint/Fill/PageContourBuffers.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/PageFillMemory.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include <iostream>

namespace page_contour_buffers_replay {
inline void require(bool ok,const char* reason) { if(!ok)throw std::runtime_error(reason); }
inline void compact_raster()
{
    using namespace Slic3r;using namespace Slic3r::GUI;using namespace Slic3r::GUI::PageFill;
    GLShaderProgram shader;GLShaderProgram::ShaderFilenames files{};
    files[size_t(GLShaderProgram::EShaderType::Vertex)]="140/surface_paint/gpu_page_fill_contour.vs";
    files[size_t(GLShaderProgram::EShaderType::Fragment)]="140/surface_paint/gpu_page_fill_contour.fs";
    require(shader.init_from_files("contour_compaction_raster",files),"production contour shader unavailable");
    const float vertices[]{-.75f,-.75f,-.5f,.75f,-.75f,.5f,-.75f,.75f,0.f};
    const uint32_t faces[]{0,1,2};GLuint geometry[2]{};glGenBuffers(2,geometry);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER,geometry[0]);glBufferData(GL_SHADER_STORAGE_BUFFER,sizeof(vertices),vertices,GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER,geometry[1]);glBufferData(GL_SHADER_STORAGE_BUFFER,sizeof(faces),faces,GL_STATIC_DRAW);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER,5,geometry[0]);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,6,geometry[1]);
    constexpr uint32_t half=1u<<30,whole=1u<<31;
    std::vector<PageContourBuffers::Edge> raw{{0,0,0,0,half},{0,0,half,0,whole},
        {0,0,0,half,0},{0,half,0,whole,0},{0,0,whole,half,half},{0,half,half,whole,0}};
    auto merged=raw;cpu_sparse::compact_contours(merged,[]{});
    require(merged.size()==3,"raster fixture did not merge its split lines");
    PageContourBuffers before,after;
    require(before.append(raw.data(),raw.size(),[](uint64_t){}) && after.append(merged.data(),merged.size(),[](uint64_t){}),
            "small production raster upload");
    GLint previous_fbo=0;std::array<GLint,4> viewport{};
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&previous_fbo);glGetIntegerv(GL_VIEWPORT,viewport.data());
    GLuint fbo=0,color=0,vao=0;glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glGenTextures(1,&color);glBindTexture(GL_TEXTURE_2D,color);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,64,64,0,GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,color,0);
    require(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE,"production contour raster FBO");
    glGenVertexArrays(1,&vao);glBindVertexArray(vao);glViewport(0,0,64,64);
    glDisable(GL_DEPTH_TEST);glDisable(GL_BLEND);glDisable(GL_SCISSOR_TEST);glClearColor(0,0,0,0);
    shader.start_using();shader.set_uniform("view_model_matrix",Matrix4f(Matrix4f::Identity()));
    shader.set_uniform("clip_plane",Vec4f(1.f,0.f,0.f,0.f));
    for(unsigned perspective=0;perspective<2;++perspective)for(unsigned clipped=0;clipped<2;++clipped) {
        Matrix4f projection=Matrix4f::Identity();if(perspective)projection(3,2)=.25f;
        shader.set_uniform("projection_matrix",projection);shader.set_uniform("clip_active",bool(clipped));
        const auto raster=[&](const PageContourBuffers& buffers) {
            std::array<uint8_t,64*64*4> pixels{};glClear(GL_COLOR_BUFFER_BIT);buffers.draw();
            glReadPixels(0,0,64,64,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());return pixels;
        };
        const auto expected=raster(before),actual=raster(after);
        require(std::count(expected.begin(),expected.end(),uint8_t(255))>40,"empty production contour raster fixture");
        require(expected==actual,"merged production contour changed bounded projected/clipped raster");
    }
    shader.stop_using();glFinish();before.release();after.release();glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER,GLuint(previous_fbo));glViewport(viewport[0],viewport[1],viewport[2],viewport[3]);
    glDeleteFramebuffers(1,&fbo);glDeleteTextures(1,&color);glDeleteVertexArrays(1,&vao);glDeleteBuffers(2,geometry);
    require(glGetError()==GL_NO_ERROR,"production contour raster cleanup");
    std::cout<<"ContourCompactionRaster production_shader=1 projected_clipped_cases=4 exact_pixels=passed\n";
}
inline void run()
{
    using namespace Slic3r;
    using namespace Slic3r::GUI;
    using namespace Slic3r::GUI::PageFill;
    const auto host_before=surface_paint_host_memory().stats().used_bytes;
    SurfacePaintHostMemoryScope scope(ContourLimits::data_bytes+(32ull<<20));
    {
        using Edge=PageContourBuffers::Edge;
        // Exercise every block at the configured maximum payload.
        SurfacePaintHostVector<Edge> edges(ContourLimits::data_bytes/sizeof(Edge));
        for(size_t i=0;i<edges.size();++i)edges[i]={uint32_t(i/1024u),0u,0u,uint32_t(i%1024u),uint32_t(i%1024u+1u)};
        PageContourBuffers buffers;
        GpuPaintMeshResources resource;
        uint64_t retained=0,peak=0,admissions=0;
        const auto admit=[&](uint64_t total) {
            ++admissions;
            require(total==ContourLimits::data_bytes,"chunk admission forgot the complete resident payload");
            require(admit_current_contour(resource,total,ContourLimits::data_bytes,retained,peak),"bounded contour admission");
        };
        unsigned steps=0;
        while(!buffers.append(edges.data(),edges.size(),admit)) {
            ++steps;
            require(buffers.bytes()==uint64_t(steps)*ContourLimits::chunk_bytes,"upload continuation exceeded one chunk");
            require(steps<ContourLimits::max_chunks,"contour upload stalled");
        }
        require(steps+1u==ContourLimits::max_chunks && admissions==ContourLimits::max_chunks &&
                buffers.count()==ContourLimits::max_chunks && buffers.bytes()==ContourLimits::data_bytes,
                "maximum contour upload did not complete in bounded chunks");
        std::array<Edge,256> sample{};
        for(size_t block=0;block<buffers.count();++block) {
            glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers.names()[block]);
            GLint64 size=0;glGetBufferParameteri64v(GL_SHADER_STORAGE_BUFFER,GL_BUFFER_SIZE,&size);
            require(size==GLint64(ContourLimits::chunk_bytes),"wrong actual GPU block size");
            for(size_t offset=0;offset<ContourLimits::chunk_bytes/sizeof(Edge);offset+=sample.size()) {
                glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,GLintptr(offset*sizeof(Edge)),sizeof(sample),sample.data());
                for(size_t j=0;j<sample.size();++j)
                    require(sample[j]==edges[block*(ContourLimits::chunk_bytes/sizeof(Edge))+offset+j],"GPU contour payload differs");
            }
        }
        // Each block has a distinct first root. Only its first line is visible.
        // Repeating block zero preserves primitive count but misses the other markers.
        constexpr GLsizei marker_width=8*ContourLimits::max_chunks;
        const char* code=R"(#version 430
layout(std430,binding=2) readonly buffer Edges {uvec4 edges[];};
uniform float marker_width;
void main(){uint line=uint(gl_VertexID)/2u;uint block=edges[line*2u].x/512u;
 vec2 p=vec2(1.5+8.*float(block),(gl_VertexID&1)==0?1.5:6.5);
 gl_Position=line==0u?vec4(p/vec2(marker_width*.5,4.)-1.,0.,1.):vec4(2.,2.,0.,1.);})";
        const GLuint shader=glCreateShader(GL_VERTEX_SHADER);glShaderSource(shader,1,&code,nullptr);glCompileShader(shader);
        const char* fragment_code="#version 430\nout vec4 c;void main(){c=vec4(1);}";
        const GLuint fragment=glCreateShader(GL_FRAGMENT_SHADER);glShaderSource(fragment,1,&fragment_code,nullptr);glCompileShader(fragment);
        const GLuint program=glCreateProgram();glAttachShader(program,shader);glAttachShader(program,fragment);glLinkProgram(program);
        GLint okay=0;glGetProgramiv(program,GL_LINK_STATUS,&okay);require(okay==GL_TRUE,"contour draw fixture shader");
        GLuint vao=0,query=0;glGenVertexArrays(1,&vao);glBindVertexArray(vao);glGenQueries(1,&query);
        GLint previous_fbo=0;std::array<GLint,4> viewport{};
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&previous_fbo);glGetIntegerv(GL_VIEWPORT,viewport.data());
        GLuint fbo=0,color=0;glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glGenTextures(1,&color);glBindTexture(GL_TEXTURE_2D,color);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,marker_width,8,0,GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,color,0);
        require(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE,"contour marker FBO");
        glViewport(0,0,marker_width,8);glDisable(GL_DEPTH_TEST);glDisable(GL_BLEND);glDisable(GL_SCISSOR_TEST);
        glUseProgram(program);glClearColor(0,0,0,0);glClear(GL_COLOR_BUFFER_BIT);
        glUniform1f(glGetUniformLocation(program,"marker_width"),float(marker_width));
        const auto markers=[&] {
            std::array<uint8_t,ContourLimits::max_chunks*8u*8u*4u> pixels{};glReadPixels(0,0,marker_width,8,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());
            for(size_t block=0;block<ContourLimits::max_chunks;++block)if(pixels[(4*marker_width+1+8*block)*4]!=255)return false;
            return true;
        };
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,2,buffers.names()[0]);
        for(size_t block=0;block<ContourLimits::max_chunks;++block)glDrawArrays(GL_LINES,0,GLsizei(2u*ContourLimits::chunk_bytes/sizeof(Edge)));
        require(!markers(),"raster fixture accepted repeated copies of the first block");
        glClear(GL_COLOR_BUFFER_BIT);glBeginQuery(GL_PRIMITIVES_GENERATED,query);
        buffers.draw();
        glEndQuery(GL_PRIMITIVES_GENERATED);
        require(markers(),"multi-buffer draw omitted or rebound a contour block");
        GLuint64 primitives=0;glGetQueryObjectui64v(query,GL_QUERY_RESULT,&primitives);
        require(primitives==edges.size(),"multi-buffer draw lost or duplicated line primitives");
        glUseProgram(0);glBindVertexArray(0);glDeleteQueries(1,&query);glDeleteVertexArrays(1,&vao);
        glDeleteProgram(program);glDeleteShader(shader);glDeleteShader(fragment);
        glBindFramebuffer(GL_FRAMEBUFFER,GLuint(previous_fbo));glViewport(viewport[0],viewport[1],viewport[2],viewport[3]);
        glDeleteFramebuffers(1,&fbo);glDeleteTextures(1,&color);
        glFinish();buffers.release();
        require(buffers.bytes()==0u && buffers.count()==0u,"contour owner did not release all blocks");
        bool refused=false;
        try { buffers.append(edges.data(),edges.size()+1u,admit); }catch(const std::runtime_error&) { refused=true; }
        require(refused && buffers.count()==0u,"oversize contour partly allocated GPU storage");
        // Admission is repeated for every continuation; previous blocks remain owned on refusal.
        require(!buffers.append(edges.data(),edges.size(),admit),"partial fixture unexpectedly complete");
        const GLuint original=buffers.names()[0];refused=false;
        try { buffers.append(edges.data(),edges.size(),[](uint64_t){throw std::runtime_error("new scene pressure");}); }
        catch(const std::runtime_error&) { refused=true; }
        require(refused && buffers.count()==1u && buffers.names()[0]==original && buffers.bytes()==ContourLimits::chunk_bytes,
                "failed continuation leaked/replaced an owned block");
        glFinish();buffers.release();
        require(glGetError()==GL_NO_ERROR,"contour GL errors or cleanup");
        std::cout<<"ContourBuffers exact_bytes="<<ContourLimits::data_bytes<<" blocks="<<buffers.names().size()
            <<" drawn_lines="<<primitives<<" raster_markers="<<ContourLimits::max_chunks
            <<" negative_control=rejected cap_and_pressure_cleanup=passed\n";
    }
    // Earlier page-index workers may retire their allocations during this
    // replay. Check this synchronous fixture's own quota, not global equality.
    require(scope.valid && scope.used_bytes==0u,"contour replay retained private Host data");
    std::cout<<"ContourHostBoundary before="<<host_before
        <<" after="<<surface_paint_host_memory().stats().used_bytes
        <<" private_retained="<<scope.used_bytes<<'\n';
    scope.close();
    compact_raster();
}
}
