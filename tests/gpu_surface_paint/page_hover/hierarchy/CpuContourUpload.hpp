#pragma once
// Included in the native test namespace, after shader/retirement helpers.
struct CpuContourUpload {
    GLuint buffer=0,draw_program=0;
    GLint previous_program=0;
    GLsync fence=nullptr;
    uint64_t bytes=0;
    bool submitted=false,ready=false,program_bound=false,capture_vertices=false;
    ~CpuContourUpload() {
        if(draw_program) {
            GLint current=0;glGetIntegerv(GL_CURRENT_PROGRAM,&current);
            if(program_bound&&GLuint(current)==draw_program)glUseProgram(GLuint(previous_program));
            glDeleteProgram(draw_program);
        }
        if(!buffer){if(fence)glDeleteSync(fence);return;}
        // Charge and retain submitted storage until an actual completion fence.
        if(submitted&&!ready) {
            try {
                if(!fence)fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);
                if(!fence)throw std::runtime_error("CPU contour retirement fence");
                RetiredBlockBuffers row;row.buffers[0]=buffer;row.bytes=bytes;row.fence=fence;
                retired_block_buffers.push_back(row);glFlush();return;
            }catch(...) { glFinish(); }
        }
        if(fence)glDeleteSync(fence);
        glDeleteBuffers(1,&buffer);block_collected_bytes+=bytes;++block_deleted_buffers;
    }
    void upload(const cpu_sparse::Selection& selected,const std::string& shader_directory,
                GLuint positions,GLuint indices,const std::function<void()>& progress,
                const std::function<void(uint64_t)>& admit,bool cancel_after_submit=false,cpu_sparse::UploadCosts* options=nullptr) {
        auto* costs=options&&options->enabled?options:nullptr;
        cpu_sparse::ScopedUploadWall wall(costs);
        {
        cpu_sparse::ScopedPipelineCost<cpu_sparse::UploadCosts> phase(costs,&cpu_sparse::UploadCosts::preflight);
        progress();bytes=selected.contours.size()*sizeof(cpu_sparse::DrawEdge);
        // Keep standard-library/control allocations within the explicitly
        // charged 128 KiB control reserve; large arbitrary shader inputs reject.
        if(shader_directory.size()>4096 || std::filesystem::file_size(std::filesystem::u8path(shader_directory)/"resident_contour.vs")>4096)
            throw std::runtime_error("CPU sparse shader control storage limit");
        if(bytes>32ull*1024*1024)throw std::runtime_error("CPU sparse contour GPU budget");
        GLint64 maximum=0;glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE,&maximum);
        if(maximum<0||bytes>uint64_t(maximum))throw std::runtime_error("CPU sparse contour capability");
        admit(bytes);
        }
        std::string vertex;
        {cpu_sparse::ScopedPipelineCost<cpu_sparse::UploadCosts> phase(costs,&cpu_sparse::UploadCosts::shader_read);
            vertex=read(shader_directory+"/resident_contour.vs");}
        capture_vertices=options&&options->capture_vertices;
        draw_program=program({{GL_VERTEX_SHADER,std::move(vertex)},
            {GL_FRAGMENT_SHADER,"#version 430\nin float clipped;out vec4 color;void main(){if(clipped>0.)discard;color=vec4(1);}"}},
            costs?&costs->shader:nullptr,capture_vertices);
        {cpu_sparse::ScopedPipelineCost<cpu_sparse::UploadCosts> phase(costs,&cpu_sparse::UploadCosts::preflight);progress();}
        if(bytes) {
            {cpu_sparse::ScopedPipelineCost<cpu_sparse::UploadCosts> phase(costs,&cpu_sparse::UploadCosts::buffer_create_bind);
            glGenBuffers(1,&buffer);glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffer);
            }
            {cpu_sparse::ScopedPipelineCost<cpu_sparse::UploadCosts> phase(costs,&cpu_sparse::UploadCosts::buffer_data);
            glBufferData(GL_SHADER_STORAGE_BUFFER,GLsizeiptr(bytes),selected.contours.data(),GL_STATIC_DRAW);submitted=true;
            if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("CPU sparse contour upload");
            }
            cpu_sparse::ScopedPipelineCost<cpu_sparse::UploadCosts> phase(costs,&cpu_sparse::UploadCosts::bindings);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,2,buffer);
        }
        {
        cpu_sparse::ScopedPipelineCost<cpu_sparse::UploadCosts> phase(costs,&cpu_sparse::UploadCosts::bindings);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,5,positions);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,6,indices);
        glGetIntegerv(GL_CURRENT_PROGRAM,&previous_program);program_bound=true;glUseProgram(draw_program);
        glUniform1i(glGetUniformLocation(draw_program,"explicit_endpoints"),1);
        if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("CPU sparse borrowed render binding");
        }
        {
        cpu_sparse::ScopedPipelineCost<cpu_sparse::UploadCosts> phase(costs,&cpu_sparse::UploadCosts::fence_create_flush);
        fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);glFlush();
        if(!fence)throw std::runtime_error("CPU sparse contour fence");
        }
        if(cancel_after_submit)throw std::runtime_error("CPU sparse injected cancellation after upload");
        {
        cpu_sparse::ScopedPipelineCost<cpu_sparse::UploadCosts> loop(costs,&cpu_sparse::UploadCosts::wait_loop);
        while(true) {
            {cpu_sparse::ScopedPipelineCost<cpu_sparse::UploadCosts> phase(costs,&cpu_sparse::UploadCosts::wait_guard);progress();}
            GLenum status=0;
            {cpu_sparse::ScopedPipelineCost<cpu_sparse::UploadCosts> phase(costs,&cpu_sparse::UploadCosts::wait_call);
                status=glClientWaitSync(fence,GL_SYNC_FLUSH_COMMANDS_BIT,1000000);}
            if(costs) {
                ++costs->wait_polls;costs->last_wait_status=status;
                if(status==GL_ALREADY_SIGNALED)++costs->already_signaled;
                else if(status==GL_CONDITION_SATISFIED)++costs->condition_satisfied;
                else if(status==GL_TIMEOUT_EXPIRED)++costs->timeouts;
                else if(status==GL_WAIT_FAILED)++costs->wait_failed;
            }
            if(status==GL_WAIT_FAILED)throw std::runtime_error("CPU sparse contour fence wait");
            if(status==GL_ALREADY_SIGNALED||status==GL_CONDITION_SATISFIED)break;
        }
        }
        ready=true;if(costs)costs->complete=true;
    }
    void audit(const cpu_sparse::Selection& selected)const {
        if(!ready)throw std::runtime_error("CPU sparse contour not ready");
        // Bounded audit after the cold endpoint, including every output byte.
        std::array<cpu_sparse::DrawEdge,2048> chunk{};
        if(bytes)glBindBuffer(GL_COPY_READ_BUFFER,buffer);
        for(size_t offset=0;offset<selected.contours.size();) {
            const auto count=std::min(chunk.size(),selected.contours.size()-offset);
            glGetBufferSubData(GL_COPY_READ_BUFFER,GLintptr(offset*sizeof(chunk[0])),GLsizeiptr(count*sizeof(chunk[0])),chunk.data());
            if(glGetError()!=GL_NO_ERROR||!std::equal(chunk.begin(),chunk.begin()+count,selected.contours.begin()+offset))
                throw std::runtime_error("CPU sparse contour payload mismatch");
            offset+=count;
        }
    }
};
