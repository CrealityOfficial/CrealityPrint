#pragma once
#include "CpuPageContour.hpp"
#include <glad/gl.h>
#include <array>

namespace Slic3r::GUI::PageFill {
// GL-thread owner. The session fences outstanding uploads/draws before release.
// Keeping bounded resident blocks avoids reuploading the same contour every frame.
class PageContourBuffers {
public:
    using Edge = std::array<uint32_t,8>;
    static_assert(sizeof(Edge)==ContourLimits::edge_bytes,"contour shader layout changed");
    PageContourBuffers()=default;
    ~PageContourBuffers(){release();}
    PageContourBuffers(const PageContourBuffers&)=delete;
    PageContourBuffers& operator=(const PageContourBuffers&)=delete;
    PageContourBuffers(PageContourBuffers&&)=delete;
    PageContourBuffers& operator=(PageContourBuffers&&)=delete;

    template<class Admit>
    bool append(const Edge* data,size_t edges,Admit admit)
    {
        const uint64_t total=contour_data_bytes(edges);
        if((edges && !data) || (m_started && total!=m_total))
            throw std::runtime_error("Page fill contour input changed");
        // Reserve the complete target at each continuation, including prior blocks.
        admit(total);
        if(!m_started){m_total=total;m_started=true;}
        if(m_bytes==total)return true;
        const uint64_t bytes=std::min(ContourLimits::chunk_bytes,total-m_bytes);
        GLint64 maximum=0;glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE,&maximum);
        if(maximum<0 || bytes>uint64_t(maximum))throw std::runtime_error("Page fill contour capability");
        if(m_count>=m_names.size())throw std::runtime_error("Page fill contour chunk capacity");
        const auto offset = m_bytes / sizeof(Edge);
        const auto index = m_count;
        glGenBuffers(1,&m_names[index]);
        if(!m_names[index])throw std::runtime_error("Page fill contour allocation failed");
        ++m_count;m_sizes[index]=bytes;m_bytes+=bytes;
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,m_names[index]);
        glBufferData(GL_SHADER_STORAGE_BUFFER,GLsizeiptr(bytes),data+offset,GL_STATIC_DRAW);
        if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("Page fill contour upload failed");
        return m_bytes==m_total;
    }
    void draw() const
    {
        if(!m_started || m_bytes!=m_total)throw std::runtime_error("Page fill incomplete contour draw");
        for(size_t i=0;i<m_count;++i) {
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,2,m_names[i]);
            glDrawArrays(GL_LINES,0,GLsizei(2u*(m_sizes[i]/sizeof(Edge))));
        }
    }
    void release() noexcept
    {
        for(auto& name:m_names)if(name){glDeleteBuffers(1,&name);name=0;}
        m_sizes={};m_count=0;m_bytes=0;m_total=0;m_started=false;
    }
    uint64_t bytes()const noexcept{return m_bytes;}
    size_t count()const noexcept{return m_count;}
    const std::array<GLuint,ContourLimits::max_chunks>& names()const noexcept{return m_names;}
private:
    std::array<GLuint,ContourLimits::max_chunks> m_names{};
    std::array<uint64_t,ContourLimits::max_chunks> m_sizes{};
    size_t m_count=0;
    uint64_t m_bytes=0,m_total=0;
    bool m_started=false;
};
}
