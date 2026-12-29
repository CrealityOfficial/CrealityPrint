#pragma once
// Real GL growth at the same inventory/admission seam used by GUI upload.
namespace {
namespace cpu_page_admission_regression {
#include "page_hover/MemoryAdmission.hpp"
void run()
{
    struct Buffers {
        std::array<GLuint,2> names{};
        GLint previous=0;
        Buffers(){glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING,&previous);glGenBuffers(2,names.data());}
        ~Buffers(){glDeleteBuffers(2,names.data());glBindBuffer(GL_SHADER_STORAGE_BUFFER,GLuint(previous));}
    } buffers;
    GpuPaintMeshResources resource;
    resource.source_position_buffer=buffers.names[0];
    resource.vertex_vbo=buffers.names[0]; // A borrowed alias is charged once.
    glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers.names[0]);
    const std::array<uint32_t,16> original{{123u,456u}};
    glBufferData(GL_SHADER_STORAGE_BUFFER,sizeof(original),original.data(),GL_STATIC_DRAW);
    uint64_t retained=retained_gpu_bytes(resource),peak=0;
    require(retained==64u && gpu_paint_persistent_hierarchy_admit_peak_residency(retained,32u,100u,peak),
        "pre-growth contour fixture must fit the production peak budget");
    // A real display derivative grows while geometry names and Page stay fixed.
    resource.root_display_buffer=buffers.names[1];
    glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers.names[1]);
    glBufferData(GL_SHADER_STORAGE_BUFFER,32u,original.data(),GL_STATIC_DRAW);
    require(!admit_current_contour(resource,32u,100u,retained,peak) && retained==96u && peak==128u,
        "GUI contour admitted against stale pre-worker production GPU bytes");
    glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers.names[0]);
    std::array<uint32_t,16> after{};
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,sizeof(after),after.data());
    require(after==original && glGetError()==GL_NO_ERROR,"contour refusal changed borrowed source storage");
    glDeleteBuffers(1,&buffers.names[1]);buffers.names[1]=0u;resource.root_display_buffer=0u;
    require(admit_current_contour(resource,32u,100u,retained,peak) && retained==64u && peak==96u,
        "fresh inventory did not recover after derived ownership was removed");
}
}
}
