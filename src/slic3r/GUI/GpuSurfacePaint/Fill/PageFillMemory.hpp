#pragma once
#include "../Rendering/MeshResources.hpp"
#include "../Rendering/PagedStoreResidency.hpp"
#include <glad/gl.h>
#include <algorithm>
#include <array>
#include <stdexcept>

namespace Slic3r::GUI::PageFill {
// Conservative GPU allocation accounting on the GL owner thread.
// Renderer buffer aliases are deduplicated. Page residency is counted separately
// (possible cross-owner aliases overestimate, never increase the memory grant).
inline uint64_t retained_gpu_bytes(const GpuPaintMeshResources& r){
    uint64_t bytes=r.paged_store_residency?r.paged_store_residency->resident_bytes():0;
    const auto add=[&](uint64_t value){if(value>UINT64_MAX-bytes)throw std::runtime_error("hover retained memory overflow");bytes+=value;};
    if(r.page_authority_residency_pending&&r.page_authority_residency_pending!=r.paged_store_residency)
        add(r.page_authority_residency_pending->resident_bytes());
    std::array<GLuint,256> seen{};size_t count=0;
    const auto buffer=[&](GLuint name){
        if(!name||std::find(seen.begin(),seen.begin()+count,name)!=seen.begin()+count)return;
        if(count==seen.size())throw std::runtime_error("hover memory inventory capacity");
        seen[count++]=name;GLint64 size=0;glBindBuffer(GL_SHADER_STORAGE_BUFFER,name);
        glGetBufferParameteri64v(GL_SHADER_STORAGE_BUFFER,GL_BUFFER_SIZE,&size);
        if(size<0||glGetError()!=GL_NO_ERROR)throw std::runtime_error("hover memory inventory unavailable");
        add(uint64_t(size));
    };
    for(const auto name:{r.vertex_vbo,r.index_ibo,r.source_position_buffer,r.source_facet_index_buffer,
        r.source_chunk_facet_buffer,r.source_facet_normal_ssbo,r.committed_active_root_buffer,
        r.facet_neighbor_ssbo,r.facet_state_tbo_buffer,r.domain_facet_desc_ssbo,r.domain_page_desc_ssbo,
        r.domain_cell_desc_ssbo,r.domain_neighbor_ssbo,r.domain_cell_state_tbo_buffer,
        r.pending_input_buffer,r.pending_reachable_buffer,r.height_paint_band_buffer,r.gap_preview_buffer,
        r.root_display_buffer,r.compact_mixed_root_buffer,r.compact_mixed_group_buffer,r.compact_mixed_group_tail_buffer,
        r.legacy_compact_root_buffer,r.legacy_compact_group_buffer,r.legacy_compact_group_tail_buffer,
        r.hierarchy_lookup_fault_query.detail_buffer,r.sparse_domain.root_link_ssbo,r.sparse_domain.child_block_pool_ssbo,r.sparse_domain.pool_metadata_ssbo})buffer(name);
    for(const auto* image:{&r.persistent_hierarchy.committed,&r.persistent_hierarchy.candidate})
        for(const auto name:{image->header_ssbo,image->root_ssbo,image->child_block_ssbo,image->pool_slot_ssbo})buffer(name);
    for(const auto& entry:r.compact_display_history_cache)
        for(const auto name:{entry.root_display_buffer,entry.mixed_root_buffer,entry.mixed_group_buffer,entry.mixed_tail_buffer})buffer(name);
    // These production cache renderbuffers are RGBA8 / depth-stencil. Eight
    // bytes/sample is a conservative charge, including the actual MSAA count.
    GLint previous=0;glGetIntegerv(GL_RENDERBUFFER_BINDING,&previous);
    for(const auto name:{r.hover_frame_cache_color_renderbuffer,r.hover_frame_cache_depth_stencil_renderbuffer,r.pending_color_cache.color}){
        if(!name)continue;glBindRenderbuffer(GL_RENDERBUFFER,name);GLint w=0,h=0,samples=0;
        glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_WIDTH,&w);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_HEIGHT,&h);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_SAMPLES,&samples);
        glBindRenderbuffer(GL_RENDERBUFFER,GLuint(previous));
        if(w<0||h<0||samples<0||glGetError()!=GL_NO_ERROR)throw std::runtime_error("hover renderbuffer accounting unavailable");
        const uint64_t pixels=uint64_t(w)*uint64_t(h),factor=8u*uint64_t(std::max(1,samples));
        if(pixels>UINT64_MAX/factor)throw std::runtime_error("hover renderbuffer accounting overflow");add(pixels*factor);
    }
    return bytes;
}

inline bool admit_current_contour(const GpuPaintMeshResources& resource,uint64_t allocation,
    uint64_t budget,uint64_t& retained,uint64_t& peak)
{
    // Display derivatives can grow while the CPU selection worker is running.
    retained=retained_gpu_bytes(resource);
    return gpu_paint_persistent_hierarchy_admit_peak_residency(retained,allocation,budget,peak);
}

}
