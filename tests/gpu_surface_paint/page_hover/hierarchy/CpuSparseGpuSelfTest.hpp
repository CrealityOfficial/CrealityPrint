#pragma once
// Included in Native.hpp's private namespace, after CpuSparseExperiment.hpp.
inline void cpu_sparse_gpu_require(bool value,const char* reason) {
    if(!value)throw std::runtime_error(reason);
}

struct CpuSparseTestBuffers {
    std::array<GLuint,6> names{};
    CpuSparseTestBuffers(){glGenBuffers(GLsizei(names.size()),names.data());}
    ~CpuSparseTestBuffers(){glDeleteBuffers(GLsizei(names.size()),names.data());}
    CpuSparseTestBuffers(const CpuSparseTestBuffers&)=delete;
    CpuSparseTestBuffers& operator=(const CpuSparseTestBuffers&)=delete;
};

struct CpuSparseGpuFixture {
    CpuSparseTestBuffers owned;
    std::array<std::vector<uint8_t>,6> original;
    template<class T> void initialize(size_t slot,const T& value) {
        const auto* begin=reinterpret_cast<const uint8_t*>(value.data());
        original[slot].assign(begin,begin+value.size()*sizeof(typename T::value_type));
    }
    CpuSparseGpuFixture() {
        initialize(0,std::array<uint8_t,2>{255,255});
        // Deliberately unsorted: GlSource must order its private directory.
        initialize(1,std::array<uint32_t,4>{1,0x80000001u,0,0x80000000u});
        initialize(2,std::array<uint32_t,4>{4,1,1,1});
        initialize(3,std::array<uint32_t,4>{2,3,4,5});
        initialize(4,std::array<float,9>{-.75f,-.75f,0,.75f,-.75f,0,-.75f,.75f,0});
        initialize(5,std::array<uint32_t,3>{0,1,2});
        reset();
    }
    void reset()const {
        for(size_t i=0;i<owned.names.size();++i) {
            glBindBuffer(GL_COPY_WRITE_BUFFER,owned.names[i]);
            glBufferData(GL_COPY_WRITE_BUFFER,GLsizeiptr(original[i].size()),original[i].data(),GL_STATIC_DRAW);
        }
        cpu_sparse_gpu_require(glGetError()==GL_NO_ERROR,"GPU fixture upload");
    }
    void capacity_identity()const {
        for(size_t i=0;i<owned.names.size();++i) {
            GLint64 bytes=0;glBindBuffer(GL_COPY_READ_BUFFER,owned.names[i]);
            glGetBufferParameteri64v(GL_COPY_READ_BUFFER,GL_BUFFER_SIZE,&bytes);
            cpu_sparse_gpu_require(glIsBuffer(owned.names[i])&&bytes==GLint64(original[i].size()),
                "GPU fixture source identity changed");
        }
    }
    void unchanged()const {
        capacity_identity();
        for(size_t i=0;i<owned.names.size();++i) {
            std::vector<uint8_t> bytes(original[i].size());
            glBindBuffer(GL_COPY_READ_BUFFER,owned.names[i]);
            glGetBufferSubData(GL_COPY_READ_BUFFER,0,GLsizeiptr(bytes.size()),bytes.data());
            cpu_sparse_gpu_require(bytes==original[i],"GPU fixture source bytes changed");
        }
        cpu_sparse_gpu_require(glGetError()==GL_NO_ERROR,"GPU fixture source audit");
    }
    cpu_sparse::Buffers buffers()const {
        return {owned.names[0],owned.names[1],owned.names[2],owned.names[3],2,16,32,16,2};
    }
    void word(size_t slot,size_t offset,uint32_t value)const {
        glBindBuffer(GL_COPY_WRITE_BUFFER,owned.names[slot]);
        glBufferSubData(GL_COPY_WRITE_BUFFER,GLintptr(offset),4,&value);
        cpu_sparse_gpu_require(glGetError()==GL_NO_ERROR,"GPU fixture word mutation");
    }
};

// CPU upload temporaries die before constructing the candidate GlSource.
// This valid near-cap directory leaves exactly one root and one group page.
struct CpuSparseLargeGpuFixture {
    CpuSparseTestBuffers owned;
    static constexpr std::array<uint64_t,4> sizes{3000000,16678912,65536,48000};
    CpuSparseLargeGpuFixture() {
        std::vector<uint8_t> labels(3000000,4);
        std::vector<std::array<uint32_t,2>> directory(2084864);
        for(uint32_t i=0;i<directory.size();++i)directory[i]={i,0x80000000u};
        std::vector<uint32_t> groups(113536/4,4);
        const std::array<const void*,4> data{labels.data(),directory.data(),groups.data(),groups.data()+65536/4};
        for(size_t i=0;i<sizes.size();++i) {
            glBindBuffer(GL_COPY_WRITE_BUFFER,owned.names[i]);
            glBufferData(GL_COPY_WRITE_BUFFER,GLsizeiptr(sizes[i]),data[i],GL_STATIC_DRAW);
        }
        cpu_sparse_gpu_require(glGetError()==GL_NO_ERROR,"large GPU cache-cap fixture upload");
    }
    cpu_sparse::Buffers buffers()const {
        return {owned.names[0],owned.names[1],owned.names[2],owned.names[3],3000000,16678912,113536,65536,3000000};
    }
    uint64_t gpu_bytes()const {
        uint64_t total=0;
        for(size_t i=0;i<sizes.size();++i) {
            GLint64 bytes=0;glBindBuffer(GL_COPY_READ_BUFFER,owned.names[i]);
            glGetBufferParameteri64v(GL_COPY_READ_BUFFER,GL_BUFFER_SIZE,&bytes);
            cpu_sparse_gpu_require(glIsBuffer(owned.names[i])&&bytes==GLint64(sizes[i]),"large GPU cache-cap source identity");
            total+=uint64_t(bytes);
        }
        return total;
    }
    void unchanged()const {
        cpu_sparse_gpu_require(gpu_bytes()==19792448,"large GPU cache-cap fixture actual bytes");
        std::array<uint32_t,16384> words{};
        for(size_t slot=0;slot<sizes.size();++slot) {
            glBindBuffer(GL_COPY_READ_BUFFER,owned.names[slot]);
            for(uint64_t offset=0;offset<sizes[slot];) {
                const auto count=std::min(uint64_t(words.size()*4),sizes[slot]-offset);
                glGetBufferSubData(GL_COPY_READ_BUFFER,GLintptr(offset),GLsizeiptr(count),words.data());
                for(size_t i=0;i<count/4;++i) {
                    const auto index=offset/4+i;
                    const uint32_t expected=slot==0?0x04040404u:slot==1?
                        (index%2?0x80000000u:uint32_t(index/2)):4u;
                    cpu_sparse_gpu_require(words[i]==expected,"large GPU cache-cap source bytes changed");
                }
                offset+=count;
            }
        }
        cpu_sparse_gpu_require(glGetError()==GL_NO_ERROR,"large GPU cache-cap fixture source audit");
    }
};

// Restore the framebuffer, raster and pixel-pack state that the native Guard
// deliberately does not own. The surrounding Guard restores SSBO/VAO/program.
struct CpuSparseTestFramebuffer {
    GLuint framebuffer=0,texture=0,vao=0;
    GLint draw=0,read_target=0,texture0=0,pack_buffer=0,unpack_buffer=0;
    std::array<GLint,4> viewport{},pack{};
    std::array<GLfloat,4> clear{};
    std::array<GLboolean,4> mask{};
    GLfloat width=1;
    static constexpr std::array<GLenum,9> capabilities{GL_BLEND,GL_SCISSOR_TEST,GL_STENCIL_TEST,
        GL_CULL_FACE,GL_RASTERIZER_DISCARD,GL_DITHER,GL_MULTISAMPLE,GL_FRAMEBUFFER_SRGB,GL_LINE_SMOOTH};
    std::array<GLboolean,capabilities.size()> enabled{};
    CpuSparseTestFramebuffer() {
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read_target);
        glGetIntegerv(GL_VIEWPORT,viewport.data());glGetFloatv(GL_COLOR_CLEAR_VALUE,clear.data());
        glGetBooleanv(GL_COLOR_WRITEMASK,mask.data());glGetFloatv(GL_LINE_WIDTH,&width);
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING,&pack_buffer);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING,&unpack_buffer);
        const GLenum fields[]={GL_PACK_ALIGNMENT,GL_PACK_ROW_LENGTH,GL_PACK_SKIP_ROWS,GL_PACK_SKIP_PIXELS};
        for(size_t i=0;i<pack.size();++i)glGetIntegerv(fields[i],&pack[i]);
        for(size_t i=0;i<capabilities.size();++i)enabled[i]=glIsEnabled(capabilities[i]);
        glActiveTexture(GL_TEXTURE0);glGetIntegerv(GL_TEXTURE_BINDING_2D,&texture0);
        glGenFramebuffers(1,&framebuffer);glGenTextures(1,&texture);glGenVertexArrays(1,&vao);
    }
    ~CpuSparseTestFramebuffer() {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,GLuint(draw));glBindFramebuffer(GL_READ_FRAMEBUFFER,GLuint(read_target));
        glViewport(viewport[0],viewport[1],viewport[2],viewport[3]);glClearColor(clear[0],clear[1],clear[2],clear[3]);
        glColorMask(mask[0],mask[1],mask[2],mask[3]);glLineWidth(width);
        glBindBuffer(GL_PIXEL_PACK_BUFFER,GLuint(pack_buffer));
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER,GLuint(unpack_buffer));
        const GLenum fields[]={GL_PACK_ALIGNMENT,GL_PACK_ROW_LENGTH,GL_PACK_SKIP_ROWS,GL_PACK_SKIP_PIXELS};
        for(size_t i=0;i<pack.size();++i)glPixelStorei(fields[i],pack[i]);
        for(size_t i=0;i<capabilities.size();++i) {
            if(enabled[i])glEnable(capabilities[i]);else glDisable(capabilities[i]);
        }
        glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,GLuint(texture0));
        glDeleteVertexArrays(1,&vao);glDeleteTextures(1,&texture);glDeleteFramebuffers(1,&framebuffer);
    }
    uint32_t draw_edges(const CpuContourUpload& upload)const {
        glBindFramebuffer(GL_FRAMEBUFFER,framebuffer);glBindTexture(GL_TEXTURE_2D,texture);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER,0);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,64,64,0,GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,texture,0);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);glReadBuffer(GL_COLOR_ATTACHMENT0);
        cpu_sparse_gpu_require(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE,"CPU contour test framebuffer");
        for(auto capability:capabilities)glDisable(capability);
        glDisable(GL_DEPTH_TEST);glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);glViewport(0,0,64,64);glLineWidth(1);
        glClearColor(0,0,0,0);glClear(GL_COLOR_BUFFER_BIT);glBindVertexArray(vao);glUseProgram(upload.draw_program);
        const std::array<float,16> identity{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
        glUniformMatrix4fv(glGetUniformLocation(upload.draw_program,"view_model_matrix"),1,GL_FALSE,identity.data());
        glUniformMatrix4fv(glGetUniformLocation(upload.draw_program,"projection_matrix"),1,GL_FALSE,identity.data());
        glUniform1i(glGetUniformLocation(upload.draw_program,"clip_active"),0);
        glDrawArrays(GL_LINES,0,2);
        glBindBuffer(GL_PIXEL_PACK_BUFFER,0);glPixelStorei(GL_PACK_ALIGNMENT,4);glPixelStorei(GL_PACK_ROW_LENGTH,0);
        glPixelStorei(GL_PACK_SKIP_ROWS,0);glPixelStorei(GL_PACK_SKIP_PIXELS,0);
        std::array<uint8_t,64*64*4> pixels{};glReadPixels(0,0,64,64,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());
        cpu_sparse_gpu_require(glGetError()==GL_NO_ERROR,"CPU contour actual GL_LINES draw/read");
        uint32_t lit=0;bool center=false;
        for(uint32_t y=0;y<64;++y)for(uint32_t x=0;x<64;++x) {
            const auto offset=(y*64+x)*4;
            if(pixels[offset]==0&&pixels[offset+1]==0&&pixels[offset+2]==0)continue;
            ++lit;
            // Independently derived geometry: the selected corner's only color
            // boundary joins framebuffer (8,32) and (32,8), x+y=40.
            cpu_sparse_gpu_require(pixels[offset]==255&&pixels[offset+1]==255&&pixels[offset+2]==255&&
                x>=7&&x<=32&&y>=7&&y<=32&&x+y+1>=39&&x+y+1<=41,
                "CPU contour pixel outside independently expected boundary");
            if(x>=18&&x<=21&&y>=18&&y<=21)center=true;
        }
        cpu_sparse_gpu_require(lit>=20&&lit<=28&&center,"CPU contour expected boundary pixels missing");
        return lit;
    }
};

inline nlohmann::json cpu_sparse_gpu_checks(const std::string& shader_directory) {
    Guard outer_guard;
    cpu_sparse_gpu_require(GLAD_GL_VERSION_4_3,"CPU sparse GPU tests require GL4.3");
    cpu_sparse_gpu_require(retired_block_buffers.empty(),"CPU sparse GPU tests require no existing retirement");
    const auto host_before=surface_paint_host_memory().stats().used_bytes;
    const auto collected_before=block_collected_bytes,deleted_before=block_deleted_buffers;
    nlohmann::json tests=nlohmann::json::array();
    uint32_t lit_pixels=0;uint64_t physical_calls=0,physical_bytes=0,upload_bytes=0;
    uint64_t large_fixture_buffer_bytes=0,large_source_capacity_peak_bytes=0;
    auto fixture=std::make_unique<CpuSparseGpuFixture>();
    const auto source_names=fixture->owned.names;
    const auto open=[](uint32_t,uint32_t){return cpu_sparse::Link{};};
    const auto noop=[]{};
    const auto identity=[&]{fixture->capacity_identity();};
    const auto rejects=[](const auto& body,const char* reason) {
        bool rejected=false;
        try {body();}catch(const std::exception& error){rejected=std::string(error.what()).find(reason)!=std::string::npos;}
        cpu_sparse_gpu_require(rejected,"CPU sparse GPU expected precise rejection");
    };
    const auto test=[&](const char* name,const auto& body) {
        try {
            fixture->reset();
            uint64_t peak=0;
            {
                SurfacePaintHostMemoryScope scope(128ull<<20);
                {
                    Guard test_guard;
                    body();
                    cpu_sparse_gpu_require(glGetError()==GL_NO_ERROR,"GPU fixture body/owner cleanup left GL error");
                }
                cpu_sparse_gpu_require(glGetError()==GL_NO_ERROR,"GPU fixture Guard restoration left GL error");
                peak=scope.peak_bytes;
                cpu_sparse_gpu_require(scope.valid&&scope.used_bytes==0,"CPU sparse GPU test private ownership leak");
            }
            fixture->unchanged();
            cpu_sparse_gpu_require(surface_paint_host_memory().stats().used_bytes==host_before,"CPU sparse GPU test host leak");
            tests.push_back({{"name",name},{"passed",true},{"host_peak_bytes",peak},{"source_bytes_unchanged",true}});
        }catch(const std::exception& error) {
            tests.push_back({{"name",name},{"passed",false},{"error",error.what()}});
            fixture->reset();glFinish();(void)collect_retired_blocks();
        }
    };
    test("cache_layout_keeps_large_directory_and_pages_within_16MiB",[&] {
        constexpr uint64_t cap=16ull<<20,root_page=32ull<<10,group_page=64ull<<10;
        for(const uint64_t labels:std::array<uint64_t,6>{1,32768,32769,4ull<<20,8ull<<20,4294967295ull})
            for(const uint64_t mixed:std::array<uint64_t,4>{0,8,13ull<<20,cap-root_page-group_page}) {
                const auto slots=cpu_sparse::GlSource::cache_slots(labels,mixed);
                cpu_sparse_gpu_require(slots.first>=1&&slots.first<=128&&slots.second>=1&&slots.second<=160&&
                    slots.first<=(labels+root_page-1)/root_page&&
                    mixed+slots.first*root_page+slots.second*group_page<=cap,"GPU source-content cache layout exceeds16MiB");
            }
        cpu_sparse_gpu_require(cpu_sparse::GlSource::cache_slots(8ull<<20,13ull<<20)==std::make_pair(uint64_t(94),uint64_t(1)),
            "13MiB directory must reduce label cache to94pages");
        rejects([&]{(void)cpu_sparse::GlSource::cache_slots(8ull<<20,cap-root_page-group_page+8);},"cache cap");
        rejects([&]{(void)cpu_sparse::GlSource::cache_slots(0,0);},"cache cap");
    });
    test("actual_cache_capacity_tail_then_full_page_stays_within_16MiB",[&] {
        const auto expected_slots=cpu_sparse::GlSource::cache_slots(3000000,16678912);
        cpu_sparse_gpu_require(expected_slots==std::make_pair(uint64_t(1),uint64_t(1)),"large GPU cache-cap fixture requires one slot per cache");
        CpuSparseLargeGpuFixture large;
        large_fixture_buffer_bytes=large.gpu_bytes();
        cpu_sparse_gpu_require(large_fixture_buffer_bytes==19792448,"large GPU cache-cap fixture storage accounting");
        {
            cpu_sparse::GlSource source(large.buffers(),[&]{(void)large.gpu_bytes();},noop,open);
            const auto within_cap=[&] {
                const auto capacity=source.cached_source_capacity_bytes();
                large_source_capacity_peak_bytes=std::max(large_source_capacity_peak_bytes,capacity);
                cpu_sparse_gpu_require(capacity<=16ull*1024*1024,"actual GPU source cache vector capacities exceed16MiB");
            };
            cpu_sparse_gpu_require(source.root_token(0)==4,"large GPU cache-cap fixture label page");within_cap();
            cpu_sparse_gpu_require(source.children(4096)==std::array<uint32_t,4>{4,4,4,4},"large GPU cache-cap fixture short tail page");within_cap();
            cpu_sparse_gpu_require(source.children(0)==std::array<uint32_t,4>{4,4,4,4},"large GPU cache-cap fixture full head page");within_cap();
            cpu_sparse_gpu_require(source.costs.calls==4&&source.costs.bytes==16825216&&source.costs.evictions==1,
                "large GPU cache-cap fixture actual page-read/eviction evidence");
        }
        large.unchanged();
    });
    test("real_compact_directory_cached_split_tail_and_exact_selection",[&] {
        cpu_sparse::GlSource source(fixture->buffers(),identity,noop,open);
        cpu_sparse_gpu_require(source.root_token(1)==0x80000001u&&source.root_token(0)==0x80000000u,"GPU unsorted mixed directory lookup");
        cpu_sparse_gpu_require(source.children(0)==std::array<uint32_t,4>{4,1,1,1}&&
            source.children(1)==std::array<uint32_t,4>{2,3,4,5},"GPU group split/tail payload");
        const auto reads=source.costs.calls;
        (void)source.root_token(0);(void)source.children(1);
        cpu_sparse_gpu_require(reads==4&&source.costs.calls==reads&&source.costs.bytes==50&&
            source.costs.root_hits>0&&source.costs.group_hits>0,"GPU actual bounded reads/cache accounting");
        const auto selected=cpu_sparse::select(source,{0,0,0,1},4);
        cpu_sparse_gpu_require(selected.members==SurfacePaintHostVector<cpu_sparse::Key>{{0,0,0,1}}&&
            selected.boundaries==SurfacePaintHostVector<cpu_sparse::Boundary>{{0,0,0,1,1,0,0x80000000u,0}}&&
            selected.contours==SurfacePaintHostVector<cpu_sparse::DrawEdge>{{0,2,0x40000000u,0,0x40000000u,0,0,0}},
            "GPU-backed sparse canonical member/boundary/draw records");
        physical_calls=source.costs.calls;physical_bytes=source.costs.bytes;
    });
    test("invalid_gpu_label",[&] {
        const uint8_t label=65;glBindBuffer(GL_COPY_WRITE_BUFFER,source_names[0]);glBufferSubData(GL_COPY_WRITE_BUFFER,0,1,&label);
        rejects([&]{cpu_sparse::GlSource source(fixture->buffers(),identity,noop,open);(void)source.root_token(0);},"label invalid");
        fixture->reset();
    });
    test("invalid_gpu_group_token",[&] {
        fixture->word(2,0,65);
        rejects([&]{cpu_sparse::GlSource source(fixture->buffers(),identity,noop,open);(void)cpu_sparse::select(source,{0,0,0,1},4);},"token");
        fixture->reset();
    });
    test("missing_gpu_mixed_root",[&] {
        auto buffers=fixture->buffers();buffers.mixed_bytes=0;
        rejects([&]{cpu_sparse::GlSource source(buffers,identity,noop,open);(void)source.root_token(0);},"mixed root missing");
    });
    test("invalid_gpu_mixed_directory_token",[&] {
        fixture->word(1,4,1);
        cpu_sparse::ReadCosts costs;
        rejects([&]{cpu_sparse::GlSource source(fixture->buffers(),identity,noop,open,&costs);},"directory invalid");
        cpu_sparse_gpu_require(costs.calls==1&&costs.bytes==16&&costs.wall_ms>=0,
            "failed GPU source constructor lost actual directory read costs");
        fixture->reset();
    });
    test("gpu_physical_buffer_range",[&] {
        auto buffers=fixture->buffers();buffers.label_bytes=4;
        rejects([&]{cpu_sparse::GlSource source(buffers,identity,noop,open);(void)source.root_token(0);},"buffer range");
    });
    test("actual_source_identity_change_after_read_before_return",[&] {
        uint32_t checks=0;bool changed=false;
        cpu_sparse::ReadCosts costs;
        const auto changing_identity=[&] {
            if(++checks==3) {
                const std::array<uint8_t,3> replacement{255,255,4};
                glBindBuffer(GL_COPY_WRITE_BUFFER,source_names[0]);
                glBufferData(GL_COPY_WRITE_BUFFER,3,replacement.data(),GL_STATIC_DRAW);changed=true;
            }
            identity();
        };
        rejects([&]{cpu_sparse::GlSource source(fixture->buffers(),changing_identity,noop,open,&costs);},"identity changed");
        cpu_sparse_gpu_require(changed&&checks==3&&costs.calls==1&&costs.bytes==16,
            "GPU source change did not retain completed read evidence at post-read validation");
        fixture->reset();
    });
    test("cancellation_after_gpu_read_and_cpu_progress_reclaims_selection",[&] {
        uint64_t before=0,observed_host=0;bool cancel=false;
        const auto progress=[&] {
            if(cancel) {
                observed_host=surface_paint_host_memory().stats().used_bytes;
                throw std::runtime_error("GPU fixture CPU cancellation");
            }
        };
        cpu_sparse::GlSource source(fixture->buffers(),identity,progress,open);
        (void)source.root_token(0);(void)source.children(0);
        for(uint32_t i=0;i<251;++i)source.check();
        before=surface_paint_host_memory().stats().used_bytes;cancel=true;
        rejects([&]{(void)cpu_sparse::select(source,{0,0,0,1},4);},"CPU cancellation");
        cpu_sparse_gpu_require(source.costs.calls==4&&observed_host>before&&
            surface_paint_host_memory().stats().used_bytes==before,"GPU CPU cancellation retained partial traversal allocations");
        // The cache remains owned by source; no partial Selection escapes select.
    });
    test("empty_contour_upload_releases_completion_fence_without_buffer",[&] {
        cpu_sparse::Selection empty;GLsync completed=nullptr;GLuint deleted_program=0;
        GLint previous=0;glGetIntegerv(GL_CURRENT_PROGRAM,&previous);
        {
            Guard upload_guard;
            {
                CpuContourUpload upload;
                upload.upload(empty,shader_directory,source_names[4],source_names[5],noop,
                    [](uint64_t bytes){cpu_sparse_gpu_require(bytes==0,"empty GPU contour admission");});
                cpu_sparse_gpu_require(upload.ready&&!upload.buffer&&upload.fence&&glIsSync(upload.fence),
                    "empty GPU contour ready fence missing");
                upload.audit(empty);completed=upload.fence;deleted_program=upload.draw_program;
            }
            GLint current=0;glGetIntegerv(GL_CURRENT_PROGRAM,&current);
            cpu_sparse_gpu_require(!glIsProgram(deleted_program)&&current==previous,
                "empty GPU contour owner must delete its program and restore prior current program");
        }
        GLint restored=0;glGetIntegerv(GL_CURRENT_PROGRAM,&restored);
        cpu_sparse_gpu_require(!glIsSync(completed)&&!glIsProgram(deleted_program)&&restored==previous,
            "empty GPU contour fence/program cleanup or caller state restoration failed");
    });
    test("actual_contour_upload_audit_borrowed_bindings_and_draw",[&] {
        Guard draw_guard;
        cpu_sparse::GlSource source(fixture->buffers(),identity,noop,open);
        const auto selected=cpu_sparse::select(source,{0,0,0,1},4);
        CpuContourUpload upload;
        upload.upload(selected,shader_directory,source_names[4],source_names[5],noop,[&](uint64_t bytes) {
            cpu_sparse_gpu_require(bytes==32&&bytes<=32ull*1024*1024,"GPU contour admission bytes");upload_bytes=bytes;
        });
        cpu_sparse_gpu_require(upload.ready&&upload.submitted&&upload.bytes==32,"GPU contour draw-ready endpoint");upload.audit(selected);
        GLint edges=0,positions=0,indices=0;
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,2,&edges);glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,5,&positions);
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,6,&indices);
        cpu_sparse_gpu_require(GLuint(edges)==upload.buffer&&GLuint(positions)==source_names[4]&&GLuint(indices)==source_names[5],
            "GPU contour actual borrowed resource bindings");
        CpuSparseTestFramebuffer framebuffer;lit_pixels=framebuffer.draw_edges(upload);
    });
    test("cancellation_after_upload_submission_retains_until_fence_retirement",[&] {
        cpu_sparse::GlSource source(fixture->buffers(),identity,noop,open);
        const auto selected=cpu_sparse::select(source,{0,0,0,1},4);
        const auto collected=block_collected_bytes,deleted=block_deleted_buffers;GLuint retained=0;
        {
            CpuContourUpload upload;
            rejects([&]{upload.upload(selected,shader_directory,source_names[4],source_names[5],noop,
                [](uint64_t bytes){cpu_sparse_gpu_require(bytes==32,"GPU cancelled upload admission");},true);},"after upload");
            cpu_sparse_gpu_require(upload.submitted&&!upload.ready&&upload.buffer&&upload.fence,"GPU cancelled upload lost ownership/fence");
            retained=upload.buffer;
        }
        cpu_sparse_gpu_require(retired_block_buffers.size()==1&&glIsBuffer(retained)&&
            block_collected_bytes==collected&&block_deleted_buffers==deleted,"GPU cancelled upload returned credit before retirement");
        glFinish();cpu_sparse_gpu_require(collect_retired_blocks()&&!glIsBuffer(retained)&&
            block_collected_bytes==collected+32&&block_deleted_buffers==deleted+1,"GPU cancelled upload actual fenced deletion");
    });
    fixture->unchanged();fixture.reset();
    bool buffers_deleted=true;for(auto name:source_names)buffers_deleted=buffers_deleted&&!glIsBuffer(name);
    bool passed=buffers_deleted&&retired_block_buffers.empty()&&surface_paint_host_memory().stats().used_bytes==host_before;
    for(const auto& row:tests)passed=passed&&row.at("passed").get<bool>();
    return {{"status",passed?"passed":"failed"},{"tests",tests},{"gui_tested",false},
        {"physical_read_calls",physical_calls},{"physical_read_bytes",physical_bytes},{"contour_upload_bytes",upload_bytes},
        {"fixture_buffer_bytes",98},{"candidate_gpu_peak_bytes",upload_bytes},
        {"large_fixture_buffer_bytes",large_fixture_buffer_bytes},{"large_source_capacity_peak_bytes",large_source_capacity_peak_bytes},
        {"draw_lit_pixels",lit_pixels},{"source_bytes_unchanged",true},{"fixture_buffers_deleted",buffers_deleted},
        {"host_before_bytes",host_before},{"host_after_bytes",surface_paint_host_memory().stats().used_bytes},
        {"retirement",{{"pending_batches",retired_block_buffers.size()},
            {"collected_bytes",block_collected_bytes-collected_before},{"deleted_buffers",block_deleted_buffers-deleted_before}}}};
}
