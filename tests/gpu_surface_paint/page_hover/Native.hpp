#ifndef GPU_PAINT_PAGE_HOVER_TEST_NATIVE_HPP
#define GPU_PAINT_PAGE_HOVER_TEST_NATIVE_HPP
// Included once by TestHelper.cpp only in builds explicitly enabling this test.
#include "Hooks.hpp"
#include "SeedBarycentrics.hpp"
#include "hierarchy/BlockBudget.hpp"
#include "hierarchy/BlockRefinement.hpp"
#include "hierarchy/BlockPredicates.hpp"
#include "hierarchy/BlockWindow.hpp"
#include "hierarchy/BlockDiagnostics.hpp"
#include "hierarchy/BorrowedFacetNeighbors.hpp"
#include "hierarchy/ComponentDirectory.hpp"
#include "hierarchy/CacheArena.hpp"
#include "hierarchy/CompleteGroupLayout.hpp"
#include "hierarchy/CpuSparseSource.hpp"
#include "hierarchy/CpuSparsePageSource.hpp"
#include "hierarchy/CpuPageSeed.hpp"
#include "hierarchy/CpuPageClip.hpp"
#include "hierarchy/CpuPagePredicate.hpp"
#include "hierarchy/CpuPageRegionSession.hpp"
#include "hierarchy/CpuPageFillRegion.hpp"
#include "hierarchy/CpuPageFillBatch.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/StrokeQueue.hpp"
#include "hierarchy/CpuPageLargeOracle.hpp"
#include "hierarchy/CpuPageReferenceRaster.hpp"
#include "hierarchy/CpuSparseSelfTest.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include <fstream>
#include <filesystem>
#include <thread>
#include <future>
#include <atomic>
#include <limits>
#include <sstream>
#include <array>
#include <chrono>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace Slic3r::GUI::PageHoverTest {
namespace {
constexpr uint32_t invalid = UINT32_MAX;
constexpr uint32_t max_leaves = 262144, max_edges = 524288, hash_capacity = 524288;
constexpr uint32_t topology_capacity = 262144, topology_ways = 8, compact_hash_capacity = 524288;
uint32_t topology_bucket(uint32_t f){
    f^=f>>16;f*=0x7feb352du;f^=f>>15;f*=0x846ca68bu;f^=f>>16;
    return (f%(topology_capacity/topology_ways))*topology_ways;
}
constexpr uint64_t scratch_bytes = uint64_t(max_leaves)*16 + uint64_t(max_edges)*32 +
    uint64_t(hash_capacity)*4 + uint64_t(topology_capacity)*16 + uint64_t(max_leaves)*4 + 528u*4u + uint64_t(compact_hash_capacity)*4u + 32;
static_assert(scratch_bytes < 32u*1024u*1024u);
using Clock=std::chrono::steady_clock;
struct Guard {
    GLint program=0,active=0,array=0,storage=0,vao=0,depth=0,copy_read=0,copy_write=0;
    std::array<GLint,8> ssbo{};
    std::array<GLint64,8> ssbo_start{},ssbo_size{};
    std::array<GLint,9> textures{};
    GLboolean depth_write=GL_TRUE,depth_test=GL_FALSE;
    Guard(){
        glGetIntegerv(GL_CURRENT_PROGRAM,&program);glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&array);glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING,&storage);
        glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&copy_read);glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING,&copy_write);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&vao);glGetIntegerv(GL_DEPTH_FUNC,&depth);glGetBooleanv(GL_DEPTH_WRITEMASK,&depth_write);depth_test=glIsEnabled(GL_DEPTH_TEST);
        for(GLuint i=0;i<ssbo.size();++i){
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,i,&ssbo[i]);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START,i,&ssbo_start[i]);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE,i,&ssbo_size[i]);
        }
        for(GLuint i=0;i<textures.size();++i){glActiveTexture(GL_TEXTURE0+i);glGetIntegerv(GL_TEXTURE_BINDING_BUFFER,&textures[i]);}
    }
    ~Guard(){
        for(GLuint i=0;i<ssbo.size();++i){
            if(ssbo[i]&&ssbo_size[i]>0)glBindBufferRange(GL_SHADER_STORAGE_BUFFER,i,GLuint(ssbo[i]),GLintptr(ssbo_start[i]),GLsizeiptr(ssbo_size[i]));
            else glBindBufferBase(GL_SHADER_STORAGE_BUFFER,i,GLuint(ssbo[i]));
        }
        for(GLuint i=0;i<textures.size();++i){glActiveTexture(GL_TEXTURE0+i);glBindTexture(GL_TEXTURE_BUFFER,GLuint(textures[i]));}
        glActiveTexture(GLenum(active));glBindBuffer(GL_ARRAY_BUFFER,GLuint(array));glBindBuffer(GL_SHADER_STORAGE_BUFFER,GLuint(storage));
        glBindBuffer(GL_COPY_READ_BUFFER,GLuint(copy_read));glBindBuffer(GL_COPY_WRITE_BUFFER,GLuint(copy_write));
        glBindVertexArray(GLuint(vao));glDepthFunc(GLenum(depth));glDepthMask(depth_write);if(depth_test)glEnable(GL_DEPTH_TEST);else glDisable(GL_DEPTH_TEST);glUseProgram(GLuint(program));
    }
};
#include "hierarchy/CpuContourProgram.hpp"
void ui(GLuint p,const char* n,GLint v){glUniform1i(glGetUniformLocation(p,n),v);}
void uu(GLuint p,const char* n,GLuint v){glUniform1ui(glGetUniformLocation(p,n),v);}
#include "MemoryAdmission.hpp"
#include "hierarchy/ResidentProbe.hpp"
#include "hierarchy/BlockSource.hpp"
#include "hierarchy/BlockExperiment.hpp"
#include "hierarchy/ComponentExperiment.hpp"
#include "hierarchy/GroupCensusExperiment.hpp"
#include "hierarchy/CompleteGroupExperiment.hpp"
#include "hierarchy/CpuSparseExperiment.hpp"
#include "hierarchy/CpuSparseGpuSelfTest.hpp"
#include "hierarchy/CpuPageGui.hpp"
#include "hierarchy/CpuPageFillQuery.hpp"
#include "hierarchy/CpuPageGuiOracle.hpp"
#include "hierarchy/CpuPageLargeOracleGui.hpp"
struct ReleaseReceipt {
    uint64_t bytes=0;
    nlohmann::json cpu_session;
    nlohmann::json reference_release;
    nlohmann::json probe_retirement;
    bool buffers_deleted=true,programs_deleted=true,vao_deleted=true;
    GLuint cpu_buffer=0;
    void refresh_cpu_retirement() {
        if(cpu_buffer){buffers_deleted=glIsBuffer(cpu_buffer)==GL_FALSE;if(buffers_deleted)cpu_buffer=0u;}
    }
} last_release;
struct Experiment {
    bool parent_page_reuse=false;
    std::unique_ptr<CpuPageGui> cpu_page;
    std::unique_ptr<CpuPageFillQuery> cpu_page_fill;
    std::unique_ptr<CpuPageLargeReferenceBinding> cpu_page_large_reference;
    std::unique_ptr<BlockExperiment> blocks;
    std::unique_ptr<HierarchyResidentProbe> hierarchy_probe;
    bool armed=false,dirty=false,ready=false,fail_allocation_once=false;
    bool borrow_compact=false,compact_active=false,compact_index_ready=false,fence_is_index=false;
    std::array<GLuint,4> compact_textures{},compact_buffers{};
    uint32_t compact_roots=0,compact_groups=0,compact_split=0;
    nlohmann::json compact_checks;
    uint64_t admitted_retained_bytes=0,admitted_peak_bytes=0;
    uint64_t compact_publication=0,compact_working_revision=0,compact_logical_hash=0;
    bool parallel=false,component_complete=false,probe_pending=false,fence_is_probe=false;
    uint32_t cursor=0,dispatch_end=0,probe_root=invalid,local_steps=1;
    uint64_t local_processed=0,topology_upload_calls=0;
    uint64_t cache_hits=0,cache_misses=0,page_batches=0,hash_deferrals=0;
    uint32_t max_active_workers=0,max_batched_requests=0;
    std::array<uint32_t,528> parallel_work{};
    std::vector<std::pair<uint32_t,uint32_t>> requests;
    std::vector<uint32_t> focus_roots;
    uint32_t allocation_attempts=0;
    const void* painter=nullptr;
    int mesh=-1;
    uint32_t facet=invalid;
    Vec3f hit=Vec3f::Zero();
    Vec4f clipping=Vec4f::Zero();
    uint64_t request=0,cancelled=0,dispatches=0,draws=0,misses=0,reads=0,topology_demands=0;
    uint64_t uploads_before=0,evictions_before=0;
    GLuint compute=0,contour=0,vao=0,position=0,index=0;
    std::array<GLuint,6> buffers{};
    std::array<uint32_t,8> status{};
    SurfacePaintHostVector<std::array<uint32_t,4>> topology;
    std::array<uint8_t,topology_capacity/topology_ways> topology_next{};
    std::array<GLuint,2> timers{};
    uint64_t gpu_ns=0,topology_us=0,page_us=0,submit_us=0,fence_us=0;
    std::vector<uint32_t> pinned;
    GLsync fence=nullptr;
    std::shared_ptr<GpuPaintPagedStoreResidency> owner;
    SurfacePaintRevision revision{};
    uint64_t mesh_revision=0;
    uint64_t head_pins=0;
    uint64_t topology_uploads=0;
    uint32_t topology_entries=0,topology_resets=0;
    Clock::time_point began{},requested{};
    double elapsed_ms=0;
    std::string state="idle",error;
    ~Experiment(){dispose();}
    void dispose() noexcept {
        cpu_page_fill.reset();
        cpu_page_large_reference.reset();
        if(owner&&!pinned.empty()){auto cache=owner->page_cache_owner();if(cache)cache->clear_pins();}
        if(fence){glDeleteSync(fence);fence=nullptr;}
        // Only this test's buffers/programs are owned here. Production cache and
        // mesh names are borrowed and are never deleted or resized by this test.
        last_release={};last_release.bytes=buffers[0]?scratch_bytes:0;
        if(cpu_page) {
            const auto buffer=cpu_page->contour?cpu_page->contour->buffer:0u;
            const auto draw_program=cpu_page->contour?cpu_page->contour->draw_program:0u;
            const auto vertex_array=cpu_page->vao;
            last_release.bytes+=cpu_page->contour?cpu_page->contour->bytes:0u;
            last_release.cpu_buffer=buffer;
            cpu_page->release_reference();
            try{last_release.reference_release=cpu_page->reference_release_observation();}catch(...){last_release.reference_release=nullptr;}
            try{last_release.cpu_session=cpu_page->close_session();}
            catch(...){last_release.cpu_session=nullptr;}
            cpu_page.reset(); // Explicit command collection reports fence failures outside noexcept teardown.
            try{last_release.probe_retirement=large_oracle::CpuPageGpuProbe::retirement_observation();}
            catch(...){last_release.probe_retirement=nullptr;}
            if(buffer)last_release.buffers_deleted&=glIsBuffer(buffer)==GL_FALSE;
            if(last_release.buffers_deleted)last_release.cpu_buffer=0u;
            if(draw_program)last_release.programs_deleted&=glIsProgram(draw_program)==GL_FALSE;
            if(vertex_array)last_release.vao_deleted&=glIsVertexArray(vertex_array)==GL_FALSE;
        }
        if(buffers[0])glDeleteBuffers(GLsizei(buffers.size()),buffers.data());
        for(const auto name:buffers)if(name)last_release.buffers_deleted&=glIsBuffer(name)==GL_FALSE;
        buffers={};
        if(compute){glDeleteProgram(compute);last_release.programs_deleted&=glIsProgram(compute)==GL_FALSE;}compute=0;
        if(contour){glDeleteProgram(contour);last_release.programs_deleted&=glIsProgram(contour)==GL_FALSE;}contour=0;
        if(vao){glDeleteVertexArrays(1,&vao);last_release.vao_deleted=glIsVertexArray(vao)==GL_FALSE;}vao=0;
        if(timers[0])glDeleteQueries(2,timers.data());timers={};owner.reset();
    }
    void invalidate(const char* why){
        if(ready||state=="pending")++cancelled;
        ready=false;dirty=true;state=why;component_complete=false;probe_pending=false;probe_root=invalid;focus_roots.clear();requests.clear();compact_active=false;compact_index_ready=false;compact_textures={};compact_buffers={};
        if(fence){glDeleteSync(fence);fence=nullptr;}
        if(owner&&!pinned.empty()){auto cache=owner->page_cache_owner();if(cache)cache->clear_pins();}
        pinned.clear();head_pins=0;owner.reset();
    }
    void allocate(){
        if(buffers[0]){
            if(topology.size()!=topology_capacity||!vao||!timers[0]||!timers[1])
                throw std::runtime_error("incomplete hover scratch cannot be reused");
            return;
        }
        ++allocation_attempts;
        GLint64 limit=0;glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE,&limit);
        if(limit<GLint64(max_edges)*32)throw std::runtime_error("hover SSBO capability limit");
        const std::array<GLsizeiptr,6> sizes={GLsizeiptr(max_leaves)*16,GLsizeiptr(hash_capacity)*4,GLsizeiptr(max_edges)*32,32,GLsizeiptr(topology_capacity)*16,GLsizeiptr(max_leaves+528u+compact_hash_capacity)*4};
        std::array<GLuint,6> candidate_buffers{};std::array<GLuint,2> candidate_timers{};GLuint candidate_vao=0;
        SurfacePaintHostVector<std::array<uint32_t,4>> candidate_topology;
        try {
            glGenBuffers(GLsizei(candidate_buffers.size()),candidate_buffers.data());
            for(size_t i=0;i<candidate_buffers.size();++i){glBindBuffer(GL_SHADER_STORAGE_BUFFER,candidate_buffers[i]);glBufferData(GL_SHADER_STORAGE_BUFFER,sizes[i],nullptr,GL_DYNAMIC_DRAW);}
            if(fail_allocation_once){fail_allocation_once=false;throw std::bad_alloc();}
            candidate_topology.resize(topology_capacity);
            glGenVertexArrays(1,&candidate_vao);glGenQueries(2,candidate_timers.data());
            if(glGetError()!=GL_NO_ERROR||!candidate_vao||!candidate_timers[0]||!candidate_timers[1]||
                std::find(candidate_buffers.begin(),candidate_buffers.end(),0u)!=candidate_buffers.end())
                throw std::runtime_error("hover scratch allocation failed");
        } catch (...) {
            glDeleteBuffers(GLsizei(candidate_buffers.size()),candidate_buffers.data());
            if(candidate_vao)glDeleteVertexArrays(1,&candidate_vao);
            glDeleteQueries(2,candidate_timers.data());
            throw;
        }
        // Publish the allocation sentinel only after every CPU/GL owner exists.
        buffers=candidate_buffers;timers=candidate_timers;vao=candidate_vao;topology.swap(candidate_topology);
    }
    void reset_buffers(){
        cursor=dispatch_end=0;local_processed=topology_upload_calls=0;requests.clear();focus_roots.clear();page_batches=hash_deferrals=0;max_active_workers=max_batched_requests=0;
        status={0,0,0,0,invalid,0,0,0};std::fill(topology.begin(),topology.end(),std::array<uint32_t,4>{});topology_uploads=0;topology_entries=topology_resets=0;topology_next={};gpu_ns=topology_us=page_us=submit_us=fence_us=0;
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[1]);const uint32_t zero=0;glClearBufferData(GL_SHADER_STORAGE_BUFFER,GL_R32UI,GL_RED_INTEGER,GL_UNSIGNED_INT,&zero);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[3]);glBufferSubData(GL_SHADER_STORAGE_BUFFER,0,32,status.data());
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[4]);glClearBufferData(GL_SHADER_STORAGE_BUFFER,GL_R32UI,GL_RED_INTEGER,GL_UNSIGNED_INT,&zero);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[5]);glClearBufferData(GL_SHADER_STORAGE_BUFFER,GL_R32UI,GL_RED_INTEGER,GL_UNSIGNED_INT,&zero);compact_index_ready=false;
    }
    bool compact_matches(const GpuPaintMeshResources& resource)const{
        return compact_textures==std::array<GLuint,4>{resource.root_display_texture,resource.compact_mixed_root_texture,resource.compact_mixed_group_texture,resource.compact_mixed_group_tail_texture}&&
            compact_roots==resource.compact_mixed_roots_uploaded_bytes/8u&&compact_groups==resource.compact_mixed_uploaded_bytes/16u&&compact_split==resource.compact_mixed_group_split_bytes/4u&&
            compact_buffers==std::array<GLuint,4>{resource.root_display_buffer,resource.compact_mixed_root_buffer,resource.compact_mixed_group_buffer,resource.compact_mixed_group_tail_buffer}&&
            compact_publication==resource.compact_mixed_publication_serial&&compact_working_revision==resource.compact_mixed_working_revision&&compact_logical_hash==resource.compact_mixed_logical_hash&&
            exact_compact_current(resource);
    }
    void borrow_compact_view(const GpuPaintMeshResources& resource){
        compact_textures={resource.root_display_texture,resource.compact_mixed_root_texture,resource.compact_mixed_group_texture,resource.compact_mixed_group_tail_texture};
        compact_buffers={resource.root_display_buffer,resource.compact_mixed_root_buffer,resource.compact_mixed_group_buffer,resource.compact_mixed_group_tail_buffer};
        compact_roots=uint32_t(resource.compact_mixed_roots_uploaded_bytes/8u);compact_groups=uint32_t(resource.compact_mixed_uploaded_bytes/16u);compact_split=uint32_t(resource.compact_mixed_group_split_bytes/4u);
        if(compact_roots>compact_hash_capacity*3u/4u)throw std::runtime_error("bounded compact root index admission rejected");
        compact_publication=resource.compact_mixed_publication_serial;compact_working_revision=resource.compact_mixed_working_revision;compact_logical_hash=resource.compact_mixed_logical_hash;
        compact_active=true;
    }
    void bind(const GpuPaintPersistentHierarchyGlView& v){
        for(GLuint i=0;i<5u;++i)glBindBufferBase(GL_SHADER_STORAGE_BUFFER,i,buffers[i]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,7,buffers[5]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,5,position);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,6,index);
        const std::array<GLuint,5> t={v.root_tbo,v.child_block_tbo,v.pool_slot_tbo,v.cow_override_tbo,v.cow_parent_override_tbo};
        const char* names[]={"persistent_hierarchy_root_buffer","persistent_hierarchy_child_buffer","persistent_hierarchy_slot_buffer","persistent_hierarchy_cow_override_buffer","persistent_hierarchy_cow_parent_override_buffer"};
        for(GLuint i=0;i<t.size();++i){glActiveTexture(GL_TEXTURE0+i);glBindTexture(GL_TEXTURE_BUFFER,t[i]);ui(compute,names[i],GLint(i));}
        if(parallel){
            ui(compute,"hover_compact_enabled",compact_active);uu(compute,"hover_compact_root_count",compact_roots);uu(compute,"hover_compact_hash_capacity",compact_hash_capacity);
            const char* compact_names[]={"hover_compact_labels","hover_compact_roots","gpu_paint_compact_group_buffer","gpu_paint_compact_group_tail_buffer"};
            for(GLuint i=0;i<4u;++i){glActiveTexture(GL_TEXTURE0+5u+i);glBindTexture(GL_TEXTURE_BUFFER,compact_textures[i]?compact_textures[i]:v.cow_parent_override_tbo);ui(compute,compact_names[i],GLint(5u+i));}
            ui(compute,"gpu_paint_compact_group_count",GLint(compact_groups));ui(compute,"gpu_paint_compact_group_split_words",GLint(compact_split));
        }
        ui(compute,"persistent_hierarchy_preview_enabled",1);ui(compute,"gpu_paint_compact_mixed_draw",0);
        ui(compute,"persistent_hierarchy_root_count",GLint(v.root_count));ui(compute,"persistent_hierarchy_page_capacity",GLint(compact_active?compact_groups:v.page_capacity));
        ui(compute,"persistent_hierarchy_implicit_default_roots",v.implicit_default_roots);
        ui(compute,"persistent_hierarchy_cow_override_enabled",v.cow_override);
        ui(compute,"persistent_hierarchy_cow_root_capacity",GLint(v.cow_root_override_capacity));ui(compute,"persistent_hierarchy_cow_root_count",GLint(v.cow_root_override_count));
        ui(compute,"persistent_hierarchy_cow_base_page_capacity",GLint(v.cow_base_page_capacity));ui(compute,"persistent_hierarchy_cow_page_capacity",GLint(v.cow_override_page_capacity));ui(compute,"persistent_hierarchy_cow_page_count",GLint(v.cow_override_page_count));
        ui(compute,"persistent_hierarchy_cow_parent_override_enabled",v.cow_parent_override_tbo!=0);
        ui(compute,"persistent_hierarchy_cow_parent_root_capacity",GLint(v.cow_parent_root_override_capacity));ui(compute,"persistent_hierarchy_cow_parent_root_count",GLint(v.cow_parent_root_override_count));
        ui(compute,"persistent_hierarchy_cow_parent_base_page_capacity",GLint(v.cow_parent_base_page_capacity));ui(compute,"persistent_hierarchy_cow_parent_page_capacity",GLint(v.cow_parent_override_page_capacity));ui(compute,"persistent_hierarchy_cow_parent_page_count",GLint(v.cow_parent_override_page_count));
        ui(compute,"persistent_hierarchy_cow_parent_archive_block_count",v.cow_parent_page_cache?GLint(v.cow_parent_page_cache->archive->blocks.size()):0);
    }
    bool add_topology(uint32_t f,const std::vector<Vec3i32>& n){
        if(f>=n.size()){error="production source adjacency unavailable";return false;}
        const auto base=topology_bucket(f);uint32_t slot=base+topology_ways;
        for(uint32_t i=0;i<topology_ways;++i){
            if(topology[base+i][0]==f+1u)return true;
            if(topology[base+i][0]==0u){slot=base+i;break;}
        }
        if(slot==base+topology_ways){auto& next=topology_next[base/topology_ways];slot=base+next;next=(next+1u)%topology_ways;++topology_resets;}
        else ++topology_entries;
        topology[slot]={f+1u,uint32_t(n[f][0]+1),uint32_t(n[f][1]+1),uint32_t(n[f][2]+1)};
        ++topology_uploads;return true;
    }
    bool has_topology(uint32_t f)const{
        const auto base=topology_bucket(f);
        for(uint32_t i=0;i<topology_ways;++i)if(topology[base+i][0]==f+1u)return true;
        return false;
    }
    bool prepare_topology(uint32_t f,const std::vector<Vec3i32>& n,bool upload=true){
        // A bounded source-only neighborhood, borrowed from the production
        // adjacency. No paint/leaf traversal or connected-color result on CPU.
        std::array<uint32_t,1024> frontier{};std::array<uint32_t,2048> seen{};
        size_t begin=0,end=0;
        const auto visit=[&](uint32_t root){
            uint32_t h=(root*2654435761u)%seen.size();
            for(size_t i=0;i<seen.size();++i){if(seen[h]==root+1u)return false;
                if(seen[h]==0u){seen[h]=root+1u;return true;}h=(h+1u)%seen.size();}
            return false;
        };
        if(f>=n.size()){error="production source adjacency unavailable";return false;}
        visit(f);frontier[end++]=f;
        while(begin<end){const auto current=frontier[begin++];
            if(!add_topology(current,n))return false;
            for(int edge=0;edge<3&&end<frontier.size();++edge){const int next=n[current][edge];
                if(next<0||!visit(uint32_t(next)))continue;
                frontier[end++]=uint32_t(next);
            }
        }
        // The requested source root must survive optional neighborhood prefetch.
        if(!add_topology(f,n))return false;
        if(upload)upload_topology();
        return true;
    }
    void upload_topology(){
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[4]);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER,0,GLsizeiptr(topology.size()*sizeof(topology.front())),topology.data());++topology_upload_calls;
    }
    void prepare_parallel(const std::vector<Vec3i32>& neighbors){
        const auto cache=owner->page_cache_owner();
        if(head_pins!=cursor){focus_roots.clear();head_pins=cursor;}
        if(requests.empty())return;
        ++page_batches;
        std::sort(requests.begin(),requests.end());requests.erase(std::unique(requests.begin(),requests.end()),requests.end());
        if(!pinned.empty())cache->clear_pins();pinned.clear();
        bool topology_changed=false;
        for(const auto& request:requests){
            const uint32_t root=request.second&0x7fffffffu;
            if(root>=neighbors.size())throw std::runtime_error("parallel source root unavailable");
            if(request.second&0x80000000u)++topology_demands;else ++misses;
            if(!has_topology(root)){
                const auto start=Clock::now();
                if(!prepare_topology(root,neighbors,false))throw std::runtime_error(error);
                topology_changed=true;topology_us+=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
            }
            if(request.first==cursor&&std::find(focus_roots.begin(),focus_roots.end(),root)==focus_roots.end())focus_roots.push_back(root);
        }
        if(topology_changed){for(const auto root:focus_roots)if(!add_topology(root,neighbors))throw std::runtime_error(error);upload_topology();}
        if(compact_active){requests.clear();return;}
        pinned=focus_roots;
        if(pinned.size()>256||cache->required_pin_blocks(pinned)>cache->pin_limit_blocks())
            throw std::runtime_error("parallel focused dependency admission rejected");
        const auto optional=[&](uint32_t root){
            if(pinned.size()>=256||std::find(pinned.begin(),pinned.end(),root)!=pinned.end())return;
            pinned.push_back(root);if(cache->required_pin_blocks(pinned)>cache->pin_limit_blocks())pinned.pop_back();
        };
        for(const auto root:focus_roots)for(int edge=0;edge<3;++edge){const int next=neighbors[root][edge];if(next>=0)optional(uint32_t(next));}
        for(const auto& request:requests)optional(request.second&0x7fffffffu);
        const auto start=Clock::now();
        if(!cache->pin_roots(pinned))throw std::runtime_error("parallel Page pin admission rejected");
        page_us+=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();requests.clear();
    }
    void reject(const char* why) noexcept {
        try{error=why;}catch(...){error.clear();}
        ready=false;dirty=false;state="rejected";component_complete=false;probe_pending=false;
        if(fence){glDeleteSync(fence);fence=nullptr;}
        elapsed_ms=requested==Clock::time_point{}?0.:std::chrono::duration<double,std::milli>(Clock::now()-requested).count();
        if(owner&&!pinned.empty()){auto cache=owner->page_cache_owner();if(cache)cache->clear_pins();}
        pinned.clear();head_pins=0;
    }
    nlohmann::json observation()const {
        const auto cache=owner?owner->page_cache_owner():nullptr;
        return {{"blocks_enabled",bool(blocks)},{"blocks",blocks?blocks->observation():nlohmann::json{}},{"hierarchy_probe_enabled",bool(hierarchy_probe)},{"hierarchy_probe",hierarchy_probe?hierarchy_probe->report:nlohmann::json{}},{"compact_checks",compact_checks},{"admitted_retained_bytes",admitted_retained_bytes},{"admitted_peak_bytes",admitted_peak_bytes},{"armed",armed},{"state",state},{"error",error},{"request",request},{"cancelled",cancelled},
            {"mesh",mesh},{"facet",facet},{"ready",ready},{"fence_live",fence!=nullptr},{"dirty",dirty},{"allocation_attempts",allocation_attempts},{"selected",status[0]},{"processed",status[1]},{"edges",status[2]},{"gpu_errors",status[3]},
            {"seed_state",status[5]},{"seed_depth",status[6]},{"dispatches",dispatches},{"draws",draws},{"page_demands",misses},{"topology_demands",topology_demands},{"status_readback_bytes",reads},
            {"query_wall_ms",((state=="pending"||state=="waiting_page_owner"||state=="waiting_compact"||state=="probing")&&requested!=Clock::time_point{})?std::chrono::duration<double,std::milli>(Clock::now()-requested).count():elapsed_ms},{"scratch_bytes",buffers[0]?scratch_bytes:0},{"topology_records",topology_uploads},{"topology_cache_evictions",topology_resets},{"gpu_compute_ms",double(gpu_ns)/1e6},{"topology_prepare_ms",double(topology_us)/1000.},{"page_prepare_ms",double(page_us)/1000.},{"cpu_submit_ms",double(submit_us)/1000.},{"fence_poll_ms",double(fence_us)/1000.},
            {"borrowed_position_buffer",position},{"borrowed_index_buffer",index},{"borrowed_page_buffer",cache?cache->buffer:0u},
            {"pin_limit_blocks",cache?cache->pin_limit_blocks():0u},{"page_cache_blocks",cache?cache->cached_block_capacity:0u},{"archive_blocks",cache?cache->archive->blocks.size():0u},{"page_upload_bytes",cache?cache->uploaded_bytes-uploads_before:0u},{"page_evictions",cache?cache->eviction_count-evictions_before:0u},
            {"query_is_serial_gpu_prototype",!parallel},{"parallel",parallel},{"borrowed_compact_buffers",compact_buffers},{"compact_active",compact_active},{"compact_index_ready",compact_index_ready},{"compact_roots",compact_roots},{"compact_groups",compact_groups},{"local_steps",local_steps},{"local_processed",local_processed},{"topology_upload_calls",topology_upload_calls},{"cache_hits",cache_hits},{"cache_misses",cache_misses},
            {"max_active_workers",max_active_workers},{"max_batched_requests",max_batched_requests},{"page_demand_batches",page_batches},{"hash_deferrals",hash_deferrals}};
    }
};
std::unique_ptr<Experiment> experiment;
struct CpuPageSettings {
    std::string directory;
    bool predicates=false,reuse=false,pipeline=false,vertices=false,page_fill=false,parent_page_reuse=false;
};
// Persist settings only: exiting the tool must release every source and query.
std::optional<CpuPageSettings> cpu_page_session;
uint64_t cpu_page_attachments=0,cpu_page_releases=0;
std::string cpu_page_attach_error;
std::unique_ptr<Experiment> make_cpu_page_experiment(const CpuPageSettings& config) {
    auto candidate=std::make_unique<Experiment>();
    candidate->cpu_page=std::make_unique<CpuPageGui>(config.directory,config.predicates,config.reuse,config.pipeline,config.vertices);
    if(config.page_fill)candidate->cpu_page_fill=std::make_unique<CpuPageFillQuery>();
    candidate->parent_page_reuse=config.parent_page_reuse;candidate->armed=true;
    return candidate;
}
nlohmann::json cpu_page_lifecycle() {
    return {{"persistent",bool(cpu_page_session)},{"attached",bool(experiment)},
        {"attachments",cpu_page_attachments},{"releases",cpu_page_releases},{"error",cpu_page_attach_error}};
}
bool attach_cpu_page(const void* painter) {
    if(experiment) {
        if(cpu_page_session&&!experiment->painter)experiment->painter=painter;
        return true;
    }
    if(!cpu_page_session||!cpu_page_attach_error.empty())return false;
    try {
        experiment=make_cpu_page_experiment(*cpu_page_session);experiment->painter=painter;
        ++cpu_page_attachments;
        PaintProfiling::log_info([&](auto& log){log<<"phase=gpu_paint_test_page_lifecycle result=attached route=cpu_page attachments="
            <<cpu_page_attachments<<" releases="<<cpu_page_releases<<" selector_materialized=0";});
        return true;
    }catch(const std::exception& error){cpu_page_attach_error=error.what();return false;}
}
}
bool enabled() noexcept{return bool(cpu_page_session)||(experiment&&experiment->armed);}
bool cpu_page_predicates_enabled() noexcept{return cpu_page_session?cpu_page_session->predicates:
    (experiment&&experiment->armed&&experiment->cpu_page&&experiment->cpu_page->predicates);}
namespace {bool native_parent_page_reuse=false,native_parent_page_cache_test=false;uint64_t parent_page_reuse_count=0;}
bool parent_page_reuse_enabled() noexcept{return native_parent_page_reuse||(cpu_page_session&&cpu_page_session->parent_page_reuse)||
    (experiment&&experiment->armed&&experiment->parent_page_reuse);}
bool set_parent_page_reuse_for_native_test(bool value) noexcept {const bool previous=native_parent_page_reuse;native_parent_page_reuse=value;return previous;}
uint64_t parent_page_reuse_hits() noexcept{return parent_page_reuse_count;}
void note_parent_page_reuse() noexcept{++parent_page_reuse_count;}
bool native_parent_page_cache_test_enabled() noexcept{return native_parent_page_cache_test;}
bool set_native_parent_page_cache_test(bool value) noexcept{const bool previous=native_parent_page_cache_test;native_parent_page_cache_test=value;return previous;}
FillStatus resolve_fill(const void* painter,const std::shared_ptr<GpuPaintQueuedStroke>& stroke,
    const GpuPaintMeshResources& resource,const std::shared_ptr<const TriangleMesh>& geometry,
    const std::shared_ptr<const SurfacePaintFacetTopology>& topology,std::shared_ptr<GpuPaintRegionEdit>& output) {
    if(!enabled()||!stroke||stroke->operation!=GpuPaintOperationKind::Fill)
        return FillStatus::Unhandled;
    Guard guard;
    if(!attach_cpu_page(painter))return FillStatus::Rejected;
    if(!experiment->cpu_page||!experiment->cpu_page_fill)return FillStatus::Unhandled;
    return experiment->cpu_page_fill->resolve(painter,stroke,resource,geometry,topology,*experiment->cpu_page,output);
}
void cancel_fill(const void* painter) noexcept {
    if(experiment&&experiment->cpu_page_fill&&(!painter||experiment->cpu_page_fill->painter==painter))
        experiment->cpu_page_fill->cancel();
}
bool pending() noexcept{if(!experiment||!experiment->armed)return false;if(experiment->cpu_page)return experiment->cpu_page->state=="pending"||experiment->cpu_page->state=="waiting_source_setup";return experiment->state=="pending"||experiment->state=="waiting_page_owner"||experiment->state=="probing"||experiment->state=="waiting_compact";}
bool move(const void* painter,int mesh,uint32_t facet,const Vec3f& hit){
    if(!enabled())return false;if(!attach_cpu_page(painter))return true;auto& e=*experiment;
    if(e.cpu_page){e.cpu_page->move(painter,mesh,facet,hit);return true;}
    if(e.painter!=painter||e.mesh!=mesh||e.facet!=facet||e.hit!=hit){
        if(e.parallel&&e.component_complete&&e.painter==painter&&e.mesh==mesh&&mesh>=0&&facet!=invalid){
            e.ready=false;e.probe_pending=true;e.probe_root=invalid;e.state="probing";
            if(e.fence){glDeleteSync(e.fence);e.fence=nullptr;}
            if(e.owner&&!e.pinned.empty())e.owner->page_cache_owner()->clear_pins();e.pinned.clear();
        }else e.invalidate("pending");e.painter=painter;e.mesh=mesh;e.facet=facet;e.hit=hit;++e.request;e.requested=e.began=Clock::now();e.error.clear();if(mesh<0||facet==invalid){e.state="inactive";e.dirty=false;}}
    return true;
}
void cancel(const void* painter){
    if(experiment&&experiment->cpu_page&&experiment->cpu_page->painter==painter){experiment->cpu_page->invalidate("inactive");experiment->cpu_page->dirty=false;}
    else if(experiment&&experiment->painter==painter)experiment->invalidate("inactive");
}
void release(const void* painter) noexcept {
    if(experiment&&(!painter||experiment->painter==painter||(experiment->cpu_page&&
        (experiment->cpu_page->painter==painter||(!experiment->painter&&!experiment->cpu_page->painter))))) {
        experiment.reset();if(cpu_page_session)++cpu_page_releases;
    }
    if(!painter){cpu_page_session.reset();cpu_page_attach_error.clear();}
}
template<class Query>
nlohmann::json run_native_query(const nlohmann::json& config,const GpuPaintMeshResources& source,
    const TriangleMesh& mesh,const SurfacePaintFacetTopology& topology) {
    Guard outer_guard;
    GLint alignment=0;glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT,&alignment);
    if(alignment<=0||!source.root_display_buffer||source.root_display_uploaded_bytes<uint64_t(alignment)+32u)
        throw std::runtime_error("native component range restoration fixture unavailable");
    // Borrow existing source storage to exercise a nonzero incoming range;
    // this adds no allocation and is never accessed by the query shaders.
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER,7,source.root_display_buffer,alignment,32);
    const auto execute=[&] {
    Guard guard;
    const auto began=Clock::now();
    nlohmann::json result={{"schema","gpu_fill_native_component_v1"},{"native_pid",uint64_t(GetCurrentProcessId())},
        {"gui_started",false},{"hidden_context",true},{"source_facets",source.source_facet_count},
        {"neighbor_input","borrowed_production_facet_topology"},{"source_origin","StoreProjection"},
        {"native_error",""},{"acceptance_complete",false},{"gui_outline_tested",false},
        {"component",{{"complete",false},{"stop_reason","not started"}}}};
    try {
        Query query(config.at("shader_directory").get<std::string>(),uint32_t(source.source_facet_count),config.at("deadline_ms").get<uint32_t>(),began,config.at("budget_mib").get<uint32_t>());
        if constexpr(std::is_same_v<Query,CompleteGroupExperiment>)
            query.task_mask_statistics=config.value("stat_readback_mode",std::string("per_task"))=="task_mask";
        query.run(source,mesh,topology);
        // Diagnostic export remains source-bound even if preparation expired
        // before the first candidate allocation or dispatch.
        if(query.core.source.identity.empty())query.core.source.capture(source);
        result["component"]=query.observation();result["arm_source"]=query.core.source.snapshot();
        const auto output=std::filesystem::u8path(config.at("output").get<std::string>()).parent_path();
        const auto artifacts=std::filesystem::u8path(config.at("artifact_directory").get<std::string>());
        if(query.complete) {
            query.export_buffer(query.core.component_buffers[0],uint64_t(query.member_offset)*4,uint64_t(query.header[0])*16,output/"candidate-members.bin");
            query.export_buffer(query.core.component_buffers[0],uint64_t(query.boundary_offset)*4,uint64_t(query.header[3])*32,output/"candidate-boundary.bin");
            result["component"]["members_path"]=(output/"candidate-members.bin").u8string();
            result["component"]["boundary_path"]=(output/"candidate-boundary.bin").u8string();
        }
        if(!query.core.source.identity.empty()) {
            const auto export_start=Clock::now();query.export_source(source,topology,artifacts,config.at("annotation_token").get<uint64_t>());
            result["component"]["source_manifest"]=(artifacts/"source-manifest.json").u8string();
            result["component"]["source_export_ms"]=std::chrono::duration<double,std::milli>(Clock::now()-export_start).count();
        }
    }catch(const std::exception& e){result["native_error"]=e.what();result["component"]["complete"]=false;}
    const auto retirement_deadline=Clock::now()+std::chrono::seconds(30);
    try {
        while(!collect_retired_blocks()) {
            if(Clock::now()>=retirement_deadline)throw std::runtime_error("component retirement deadline");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }catch(const std::exception& e){result["native_error"]=result["native_error"].get<std::string>()+"; "+e.what();result["component"]["complete"]=false;}
    result["retirement"]={{"pending_batches",retired_block_buffers.size()},{"collected_bytes",block_collected_bytes},{"deleted_buffers",block_deleted_buffers}};
    return result;
    };
    auto result=execute();GLint restored=0;GLint64 start=0,size=0;
    glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,7,&restored);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START,7,&start);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE,7,&size);
    const bool valid=GLuint(restored)==source.root_display_buffer&&start==alignment&&size==32&&glGetError()==GL_NO_ERROR;
    result["ssbo_range_restore_verified"]=valid;
    if(!valid){result["native_error"]="native component SSBO subrange restoration failed";result["component"]["complete"]=false;}
    return result;
}
nlohmann::json run_native_component(const nlohmann::json& config,const GpuPaintMeshResources& source,
    const TriangleMesh& mesh,const SurfacePaintFacetTopology& topology) {
    return run_native_query<ComponentExperiment>(config,source,mesh,topology);
}
nlohmann::json cpu_sparse_core_self_test(){return cpu_sparse::core_self_test();}
nlohmann::json cpu_sparse_core_fixture(const nlohmann::json& input){return cpu_sparse::run_fixture(input);}
nlohmann::json cpu_sparse_gpu_self_test(const std::string& shader_directory){return cpu_sparse_gpu_checks(shader_directory);}
nlohmann::json run_native_cpu_sparse(const nlohmann::json& config,const GpuPaintMeshResources& source,
    const TriangleMesh& mesh,const SurfacePaintFacetTopology& topology) {
    Guard outer;
    GLint alignment=0;glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT,&alignment);
    if(alignment<=0||source.root_display_uploaded_bytes<uint64_t(alignment)+32)
        throw std::runtime_error("CPU sparse range restoration fixture unavailable");
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER,7,source.root_display_buffer,alignment,32);
    nlohmann::json result={{"schema","gpu_fill_native_component_v1"},{"native_pid",uint64_t(GetCurrentProcessId())},
        {"gui_started",false},{"hidden_context",true},{"source_facets",source.source_facet_count},
        {"neighbor_input","borrowed_production_facet_topology"},{"source_origin","StoreProjection"},
        {"native_error",""},{"acceptance_complete",false},{"gui_outline_tested",false}};
    {
        Guard inner;
        try {
            if(mesh.facets_count()!=source.source_facet_count)throw std::runtime_error("CPU sparse mesh facet identity");
            result["component"]=execute_cpu_sparse(config,source,topology);
            BlockSource certificate;certificate.capture(source);result["arm_source"]=certificate.snapshot();
            const auto artifacts=std::filesystem::u8path(config.at("artifact_directory").get<std::string>());
            const auto began=Clock::now();export_component_source(certificate,source,topology,artifacts,config.at("annotation_token").get<uint64_t>());
            result["component"]["source_manifest"]=(artifacts/"source-manifest.json").u8string();
            result["component"]["source_export_ms"]=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
        }catch(const std::exception& e){result["native_error"]=e.what();result["component"]["complete"]=false;}
        const auto deadline=Clock::now()+std::chrono::seconds(30);
        try {
            while(!collect_retired_blocks()) {
                if(Clock::now()>=deadline)throw std::runtime_error("CPU sparse retirement deadline");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }catch(const std::exception& e){result["native_error"]=e.what();result["component"]["complete"]=false;}
        result["retirement"]={{"pending_batches",retired_block_buffers.size()},{"collected_bytes",block_collected_bytes},{"deleted_buffers",block_deleted_buffers}};
    }
    GLint restored=0;GLint64 start=0,size=0;glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,7,&restored);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START,7,&start);glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE,7,&size);
    result["ssbo_range_restore_verified"]=GLuint(restored)==source.root_display_buffer&&start==alignment&&size==32&&glGetError()==GL_NO_ERROR;
    return result;
}
nlohmann::json run_native_complete_groups(const nlohmann::json& config,const GpuPaintMeshResources& source,
    const TriangleMesh& mesh,const SurfacePaintFacetTopology& topology) {
    return run_native_query<CompleteGroupExperiment>(config,source,mesh,topology);
}
nlohmann::json run_native_group_census(const nlohmann::json& config,const GpuPaintMeshResources& source,
    const TriangleMesh& mesh,const SurfacePaintFacetTopology& topology) {
    if(!GLAD_GL_VERSION_4_3)throw std::runtime_error("group census requires OpenGL4.3");
    Guard guard;const auto began=Clock::now();
    nlohmann::json result={{"schema","gpu_fill_group_census_v1"},{"native_pid",uint64_t(GetCurrentProcessId())},
        {"source_facets",source.source_facet_count},{"source_origin","StoreProjection"},{"gui_started",false},
        {"hidden_context",true},{"native_error",""},{"acceptance_complete",false},
        {"correctness_qualified",false},{"performance_qualified",false}};
    try {
        GroupCensusExperiment census(config,uint32_t(source.source_facet_count),began);
        census.run(config,source,mesh,topology);
        if(census.fine.core.source.identity.empty())census.fine.core.source.capture(source);
        result["census"]=census.observation();result["arm_source"]=census.fine.core.source.snapshot();
        const auto artifacts=std::filesystem::u8path(config.at("output").get<std::string>()).parent_path()/"artifacts";
        census.fine.export_source(source,topology,artifacts,config.at("annotation_token").get<uint64_t>());
        result["census"]["source_manifest"]=(artifacts/"source-manifest.json").u8string();
    }catch(const std::exception& e){result["native_error"]=e.what();}
    const auto until=Clock::now()+std::chrono::seconds(30);
    try {
        while(!collect_retired_blocks()) {
            if(Clock::now()>=until)throw std::runtime_error("group census retirement deadline");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }catch(const std::exception& e){result["native_error"]=result["native_error"].get<std::string>()+"; "+e.what();}
    result["retirement"]={{"pending_batches",retired_block_buffers.size()},{"collected_bytes",block_collected_bytes},{"deleted_buffers",block_deleted_buffers}};
    return result;
}
nlohmann::json command(const nlohmann::json& request,const GpuPaintMeshResources* source){
    const auto action=request.value("action",std::string("state"));
    if(action=="arm"||action=="rearm"){
        const auto engine=request.value("engine",std::string("legacy"));
        if(engine!="legacy"&&engine!="blocks"&&engine!="cpu_page")throw std::runtime_error("unknown hover engine");
        if(request.value("persistent_session",false)&&engine!="cpu_page")throw std::runtime_error("persistent session requires CPU Page engine");
        if(!GLAD_GL_VERSION_4_3)throw std::runtime_error("hover requires OpenGL 4.3");
        Guard guard;
        const uint32_t block_mib=request.value("budget_mib",32u);
        BlockSource arm_source;
        if(engine=="blocks") {
            block_budget_limit(block_mib);
            if(!source)throw std::runtime_error("block arm requires a ready production mesh");
            arm_source.capture(*source);
        }
        // Reset test ownership without a GUI frame in unarmed fill mode.
        if(action=="rearm")release(nullptr);
        if(experiment||cpu_page_session)throw std::runtime_error("hover test already armed");
        if(!collect_retired_blocks())throw std::runtime_error("previous block allocations are still retiring");
        GLint vertex_blocks=0;glGetIntegerv(GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS,&vertex_blocks);
        if(vertex_blocks<3)throw std::runtime_error("hover contour SSBO capability unavailable");
        auto candidate=std::make_unique<Experiment>();
        const auto dir=request.at("directory").get<std::string>();
        if(engine=="cpu_page") {
            const bool pipeline=request.value("pipeline_diagnostics",false),vertices=request.value("capture_vertices",false);
            if((pipeline||vertices)&&!request.value("reuse",false))
                throw std::runtime_error("pipeline evidence requires the owning cached session");
            if(vertices&&!pipeline)throw std::runtime_error("vertex evidence requires pipeline diagnostics");
            const CpuPageSettings settings{dir,request.value("predicates",false),request.value("reuse",false),
                pipeline,vertices,request.value("page_fill",false),request.value("parent_page_reuse",false)};
            if(settings.page_fill&&!settings.predicates)throw std::runtime_error("Page fill requires geometry predicates");
            if(settings.parent_page_reuse&&!settings.page_fill)throw std::runtime_error("parent Page reuse requires Page fill");
            candidate=make_cpu_page_experiment(settings);
            if(request.value("persistent_session",false))cpu_page_session=settings;
            cpu_page_attachments=1;cpu_page_releases=0;cpu_page_attach_error.clear();
            experiment=std::move(candidate);auto result=experiment->cpu_page->observation(source);
            result["page_fill_enabled"]=bool(experiment->cpu_page_fill);
            result["parent_page_reuse_enabled"]=experiment->parent_page_reuse;
            result["lifecycle"]=cpu_page_lifecycle();return result;
        }
        if(engine=="blocks") {
            const auto host=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),0);
            if(host.headroom_bytes<sizeof(BlockExperiment)+262144u)throw std::runtime_error("block host headroom admission");
            candidate->blocks=std::make_unique<BlockExperiment>(dir,block_mib,request.value("block_roots",256u));
            candidate->blocks->source=std::move(arm_source);
            if(request.contains("window")) {
                const auto& w=request.at("window");
                candidate->blocks->configure_window(BlockWindow::bounded(uint32_t(source->source_facet_count),
                    w.at("root_begin").get<uint32_t>(),w.at("root_count").get<uint32_t>(),
                    w.at("max_blocks").get<uint32_t>(),w.at("deadline_ms").get<uint32_t>()));
            }
            if(request.contains("diagnostics")) {
                const auto& d=request.at("diagnostics");
                BlockDiagnosticConfig config;config.enabled=true;
                config.retain_valid=d.at("retain_valid").get<bool>();
                config.artifact_directory=d.at("artifact_directory").get<std::string>();
                for(const auto& range:d.at("final_ranges"))
                    config.final_ranges.emplace_back(range.at(0).get<uint32_t>(),range.at(1).get<uint32_t>());
                candidate->blocks->configure_diagnostics(config);
            }
            candidate->blocks->budget_probe_requested=request.value("budget_probe",false);
            candidate->blocks->abort_after_canonical=request.value("abort_after_canonical",false);
            candidate->armed=true;experiment=std::move(candidate);return experiment->observation();
        }
        if(request.value("hierarchy_probe",false))candidate->hierarchy_probe=std::make_unique<HierarchyResidentProbe>(dir);
        candidate->compute=program({{GL_COMPUTE_SHADER,"#version 430\n"+read(dir+"/production_lookup.glsl")+read(dir+"/resident_hover.cs")}});
        candidate->contour=program({{GL_VERTEX_SHADER,read(dir+"/resident_contour.vs")},{GL_FRAGMENT_SHADER,"#version 430\nin float clipped;out vec4 color;void main(){if(clipped>0.)discard;color=vec4(1);}"}});
        candidate->parallel=request.value("parallel",false);candidate->borrow_compact=candidate->parallel&&request.value("borrow_compact",false);
        candidate->local_steps=request.value("local_steps",1u);if(candidate->local_steps<1u||candidate->local_steps>32u)throw std::runtime_error("local work bound exceeded");
        candidate->fail_allocation_once=request.value("fail_allocation_once",false);
        candidate->armed=true;experiment=std::move(candidate);
    }else if(action=="disarm"){release(nullptr);return {{"armed",false}};}
    else if(experiment&&experiment->cpu_page) {
        if(action=="reference_raster_arm") {
            auto& gui=*experiment->cpu_page;
            if(!source||!gui.ready||!gui.work||!gui.work->complete||!gui.current(*source)||
               request.at("request").get<uint64_t>()!=gui.request)
                throw std::runtime_error("reference raster requires the exact complete current query");
            const auto armed_request=gui.request;auto* pointer=&gui;
            const auto check=[pointer,armed_request]{
                if(pointer->request!=armed_request||!pointer->ready||!pointer->last_resource||
                   !pointer->current(*pointer->last_resource))
                    throw std::runtime_error("reference raster source/request changed");
            };
            Guard guard;
            gui.release_reference();
            large_oracle::CpuPageGpuProbe::Options probe;
            probe.capture_vertices=request.value("capture_vertices",false);
            probe.capture_samples=request.value("capture_samples",false);
            if(request.contains("probe_roi_gl")) {
                const auto& roi=request.at("probe_roi_gl");
                if(!roi.is_array()||roi.size()!=4u)throw std::runtime_error("GPU probe ROI needs four bounded integers");
                for(const auto& word:roi)if(!word.is_number_integer()||word.get<double>()<0.||
                    word.get<double>()>double(std::numeric_limits<int>::max()))
                    throw std::runtime_error("GPU probe ROI integer range/type");
                probe.roi_gl=roi.get<std::array<int,4>>();
            }
            if(probe.capture_vertices&&!gui.capture_vertices)
                throw std::runtime_error("GPU vertex evidence requires an initially TF-linked draw program");
            gui.reference_raster=std::make_unique<large_oracle::CpuPageReferenceRaster>(
                std::filesystem::u8path(request.at("oracle_manifest").get<std::string>()),
                std::filesystem::u8path(request.at("output_directory").get<std::string>()),check,
                request.value("fail_after_reference_draw",false),probe);
            const auto& camera=wxGetApp().plater()->get_camera();
            const Matrix4f view=(camera.get_view_matrix()*gui.transform).matrix().cast<float>();
            const Matrix4f projection=camera.get_projection_matrix().matrix().cast<float>();
            std::array<float,16> vm{},pm{};std::copy_n(view.data(),16u,vm.data());std::copy_n(projection.data(),16u,pm.data());
            const auto& viewport=camera.get_viewport();
            auto expected=gui.predicate_identity();expected.update({{"request",gui.request},{"material",gui.work->material},
                {"seed_key",gui.work->seed},{"view_model",vm},{"projection",pm},
                {"viewport",std::array<int,4>{viewport[0],viewport[1],viewport[2],viewport[3]}}});
            auto result=gui.reference_raster->observation();result["arm_identity"]=std::move(expected);return result;
        }
        if(action=="predicate_oracle")return cpu_page_predicate_oracle(*experiment->cpu_page,request,source);
        if(action=="large_predicate_oracle")return cpu_page_large_predicate_oracle(*experiment->cpu_page,experiment->cpu_page_large_reference,request,source);
        if(action=="export"){Guard guard;return experiment->cpu_page->export_selection(request,source);}
        if(action=="project_roots")return experiment->cpu_page->project_roots(request,source);
        if(action=="state") {
            auto result=experiment->cpu_page->observation(source);result["page_fill_enabled"]=bool(experiment->cpu_page_fill);
            result["parent_page_reuse_enabled"]=experiment->parent_page_reuse;
            result["lifecycle"]=cpu_page_lifecycle();
            if(experiment->cpu_page_fill)result["page_fill"]=experiment->cpu_page_fill->observation();return result;
        }
        if(action!="collect_block_retirement")throw std::runtime_error("unsupported CPU Page GUI action");
        Guard guard;collect_retired_blocks();last_release.refresh_cpu_retirement();
        return {{"block_retirement",{{"pending_batches",retired_block_buffers.size()},
            {"collected_bytes",block_collected_bytes},{"deleted_buffers",block_deleted_buffers}}}};
    }
    else if(action=="collect_block_retirement") {
        Guard guard;collect_retired_blocks();last_release.refresh_cpu_retirement();
        return {{"block_retirement",{{"pending_batches",retired_block_buffers.size()},
            {"collected_bytes",block_collected_bytes},{"deleted_buffers",block_deleted_buffers}}}};
    }
    else if(action=="elapse_request_budget"){
        if(!experiment)throw std::runtime_error("armed hover required");
        experiment->requested-=std::chrono::seconds(61);experiment->began-=std::chrono::seconds(61);
    }
    else if(action=="reject_pending"){
        if(!experiment)throw std::runtime_error("armed hover required");
        auto& e=*experiment;Guard guard;
        if(e.ready){
            // Re-submit the real completed candidate, then reject before its
            // fence is consumed. This exercises late publication after failure.
            glUseProgram(e.compute);e.bind(e.owner->view());e.ready=false;e.state="pending";
            glQueryCounter(e.timers[0],GL_TIMESTAMP);glDispatchCompute(1,1,1);
            glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT|GL_BUFFER_UPDATE_BARRIER_BIT);
            glQueryCounter(e.timers[1],GL_TIMESTAMP);e.fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);glFlush();++e.dispatches;
        }
        if(e.state!="pending"||!e.fence)throw std::runtime_error("actual outstanding hover dispatch required");
        e.reject("injected outstanding-dispatch failure");
    } else if(action!="state")throw std::runtime_error("unknown hover test action");
    auto result=experiment?experiment->observation():nlohmann::json{{"armed",bool(cpu_page_session)},{"release",{{"scratch_bytes",last_release.bytes},
        {"owned_buffers_deleted",last_release.buffers_deleted},{"owned_programs_deleted",last_release.programs_deleted},{"owned_vao_deleted",last_release.vao_deleted},
        {"cpu_session",last_release.cpu_session},{"reference_release",last_release.reference_release},
        {"probe_retirement",last_release.probe_retirement}}}};
    if(cpu_page_session&&!experiment) {
        result["engine"]="cpu_page";result["state"]=cpu_page_attach_error.empty()?"detached":"rejected";
        result["ready"]=false;result["error"]=cpu_page_attach_error;
        result["predicates"]=cpu_page_session->predicates;result["reuse_graph"]=cpu_page_session->reuse;
        result["page_fill_enabled"]=cpu_page_session->page_fill;
        result["parent_page_reuse_enabled"]=cpu_page_session->parent_page_reuse;
        result["lifecycle"]=cpu_page_lifecycle();
    }
    return result;
}
nlohmann::json advance_block_window(const GpuPaintMeshResources& source,const TriangleMesh& mesh,
    const SurfacePaintFacetTopology& neighbors) {
    if(!enabled() || !experiment || !experiment->blocks || !experiment->blocks->window.max_blocks)
        throw std::runtime_error("bounded native block arm required");
    auto& e=*experiment;Guard guard;
    if(e.state!="rejected")try {
        e.owner=source.paged_store_residency;
        e.state=e.blocks->step(source,mesh,BorrowedFacetNeighbors(neighbors),e.request)?"block_scan_finished":"pending";
    }catch(const std::exception& error){e.reject(error.what());}
    return e.observation();
}
bool render(const void* painter,int mesh,const GpuPaintMeshResources* resource,const TriangleMesh& geometry,
    const std::vector<Vec3i32>& neighbors,const Transform3d& transform,const Vec4f& clip,bool eligible,
    const std::shared_ptr<const SurfacePaintFacetTopology>& topology,
    const std::shared_ptr<const TriangleMesh>& geometry_owner,float angle_degrees,double clip_ratio){
    if(!enabled())return false;if(!attach_cpu_page(painter))return true;auto& e=*experiment;
    if(e.cpu_page) {
        Guard guard;e.cpu_page->render(painter,mesh,resource,geometry,transform,clip,eligible,topology,geometry_owner,angle_degrees,clip_ratio);return true;
    }
    if(!eligible||!resource||e.painter!=painter||e.mesh!=mesh||e.facet>=geometry.its.indices.size()){
        if(e.painter==painter&&e.mesh==mesh)e.invalidate("inactive");return true;
    }
    Guard guard;
    try{
        const auto residency=resource->paged_store_residency;
        if(e.state=="rejected"&&!e.owner)return true;
        if(!residency||residency->status()!=GpuPaintPagedStoreResidencyStatus::Ready){
            if(e.owner||e.ready||e.fence){e.invalidate("waiting_page_owner");++e.request;e.requested=e.began=Clock::now();}
            else e.state="waiting_page_owner";
            if(e.requested!=Clock::time_point{}&&Clock::now()-e.requested>std::chrono::seconds(60))
                throw std::runtime_error("bounded Page owner wait exceeded");
            return true;
        }
        if(e.blocks) {
            if(e.state=="rejected")return true;
            if(!exact_compact_current(*resource)){
                if(e.requested!=Clock::time_point{}&&Clock::now()-e.requested>std::chrono::seconds(60))throw std::runtime_error("bounded block source wait exceeded");
                e.state="waiting_compact";return true;
            }
            e.owner=residency;e.revision=residency->revision();e.mesh_revision=resource->mesh_revision;
            e.position=resource->source_position_buffer;e.index=resource->source_facet_index_buffer;
            e.state=e.blocks->step(*resource,geometry,neighbors,e.request)?"block_scan_finished":"pending";
            if(e.blocks->complete&&e.blocks->budget_probe_requested&&e.blocks->budget_report.is_null())
                e.blocks->budget_report=e.blocks->budget_probe(*resource);
            return true;
        }
        if(e.owner&&(e.owner!=residency||e.revision!=residency->revision()||e.mesh_revision!=resource->mesh_revision||
            e.position!=resource->source_position_buffer||e.index!=resource->source_facet_index_buffer||e.clipping!=clip)){e.invalidate("pending");++e.request;e.requested=e.began=Clock::now();}
        if(e.compact_active&&!e.compact_matches(*resource)){e.invalidate("pending");++e.request;e.requested=e.began=Clock::now();}
        if(e.state=="rejected")return true;
        if(e.state=="inactive"){e.state="pending";e.dirty=true;++e.request;e.requested=e.began=Clock::now();}
        const bool completed_probe=e.hierarchy_probe&&e.hierarchy_probe->complete&&e.hierarchy_probe->request_id==e.request;
        if(!e.ready&&!completed_probe&&e.requested!=Clock::time_point{}&&Clock::now()-e.requested>std::chrono::seconds(60))
            throw std::runtime_error("bounded hover request deadline exceeded");
        if(e.dirty){
            if(e.borrow_compact){
                const auto baseline=residency->page_baseline();const auto candidate=resource->root_display_projection;const auto view=residency->view();
                e.compact_checks={{"baseline_valid",baseline.valid()},{"baseline_page_authority",baseline.page_authority},{"value_key_valid",resource->compact_display_value_key.valid},
                    {"view_publication",view.publication_serial},{"view_revision",view.working_revision},{"view_hash",view.logical_hash},
                    {"baseline_revision",baseline.revision.commit_revision},{"baseline_hash",baseline.semantic_identity.visible_hash},
                    {"view_verified",view.publication_verified},{"cow_roots",view.cow_root_override_count}};
                if(candidate&&candidate->ready.load(std::memory_order_acquire)){
                    e.compact_checks["candidate"]={{"archive_matches",candidate->archive==baseline.archive},{"publication",candidate->publication_serial},{"revision",candidate->working_revision},{"hash",candidate->logical_hash},
                        {"failed",candidate->failed.load()},{"cancelled",candidate->cancelled.load()},{"complete",candidate->compact_build_complete},
                        {"mixed",candidate->mixed_roots},{"actual_mixed",candidate->compact_build_actual_mixed_roots},{"groups",candidate->compact_build_actual_groups},
                        {"coverage_groups",candidate->coverage.groups},{"coverage_mixed",candidate->coverage.mixed_roots},
                        {"labels_empty",candidate->labels.empty()},{"roots_empty",candidate->compact_mixed_roots.empty()},{"groups_empty",candidate->compact_group_words.empty()}};
                }
                e.compact_checks["page_history_certificate"]=GpuPaintRenderer{}.has_exact_ready_compact_display(*resource,baseline);
                e.compact_checks["current_display_certificate"]=exact_compact_current(*resource);
                if(!exact_compact_current(*resource)){e.state="waiting_compact";return true;}
            }
            if(e.hierarchy_probe){
                e.owner=residency;e.revision=residency->revision();e.mesh_revision=resource->mesh_revision;
                e.position=resource->source_position_buffer;e.index=resource->source_facet_index_buffer;e.clipping=clip;
                e.borrow_compact_view(*resource);
                e.state=e.hierarchy_probe->step(*resource,e.request)?"hierarchy_probe_ready":"pending";
                e.elapsed_ms=std::chrono::duration<double,std::milli>(Clock::now()-e.requested).count();
                return true;
            }
            e.error.clear();
            e.owner=residency;e.revision=residency->revision();e.mesh_revision=resource->mesh_revision;
            e.position=resource->source_position_buffer;e.index=resource->source_facet_index_buffer;e.clipping=clip;
            e.began=e.requested;
            const auto initial_cache=residency->page_cache_owner();
            if(initial_cache){e.uploads_before=initial_cache->uploaded_bytes;e.evictions_before=initial_cache->eviction_count;}
            if(!e.position||!e.index)throw std::runtime_error("production mesh buffers unavailable");
            const auto host=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),0);
            uint64_t peak=0;
            const uint64_t retained=retained_gpu_bytes(*resource);e.admitted_retained_bytes=retained;
            if(host.headroom_bytes<scratch_bytes||!gpu_paint_persistent_hierarchy_admit_peak_residency(
                retained,scratch_bytes,residency->staged_budget_bytes(),peak))
                throw std::runtime_error("hover memory admission rejected");
            e.admitted_peak_bytes=peak;
            e.allocate();e.reset_buffers();e.owner=residency;e.revision=residency->revision();e.mesh_revision=resource->mesh_revision;
            e.position=resource->source_position_buffer;e.index=resource->source_facet_index_buffer;
            e.clipping=clip;
            if(!e.position||!e.index)throw std::runtime_error("production mesh buffers unavailable");
            e.began=e.requested;e.dirty=false;e.ready=false;e.state="pending";e.dispatches=e.misses=e.reads=e.topology_demands=0;
            const auto cache=e.owner->page_cache_owner();if(!cache)throw std::runtime_error("production Page cache unavailable");
            if(cache->pinned_block_count()!=0)throw std::runtime_error("production working pins are active");
            e.uploads_before=cache->uploaded_bytes;e.evictions_before=cache->eviction_count;
            if(e.borrow_compact)e.borrow_compact_view(*resource);
        }
        // Pump several short cache faults without forcing a full GUI frame per
        // status word. The GUI owner remains interruptible between 8 ms slices.
        const auto slice_end=Clock::now()+std::chrono::milliseconds(8);
        do {
        if(!e.ready&&e.state=="pending"&&Clock::now()-e.began>std::chrono::seconds(60))
            throw std::runtime_error("bounded hover query deadline exceeded");
        if(e.fence){const auto fence_begin=Clock::now();const GLenum completed=glClientWaitSync(e.fence,0,100000u);
            e.fence_us+=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-fence_begin).count();
            if(completed==GL_TIMEOUT_EXPIRED){if(Clock::now()<slice_end)continue;return true;}
            if(completed==GL_WAIT_FAILED)throw std::runtime_error("hover completion fence failed");
            GLuint64 begin_ns=0,end_ns=0;glGetQueryObjectui64v(e.timers[0],GL_QUERY_RESULT,&begin_ns);glGetQueryObjectui64v(e.timers[1],GL_QUERY_RESULT,&end_ns);e.gpu_ns+=end_ns-begin_ns;
            glDeleteSync(e.fence);e.fence=nullptr;glBindBuffer(GL_SHADER_STORAGE_BUFFER,e.buffers[3]);glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,32,e.status.data());e.reads+=32;
            if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("hover completion GL error");
            if(e.parallel){
                glBindBuffer(GL_SHADER_STORAGE_BUFFER,e.buffers[5]);glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,sizeof(e.parallel_work),e.parallel_work.data());e.reads+=sizeof(e.parallel_work);
                if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("parallel completion GL error");
                if(e.fence_is_index){
                    if(e.parallel_work[7]!=0u)throw std::runtime_error("compact root index rejected");e.compact_index_ready=true;
                }else if(e.fence_is_probe){
                    const auto result=e.parallel_work[3];
                    if(result==1u){e.ready=true;e.probe_pending=false;e.state="ready";++e.cache_hits;e.elapsed_ms=std::chrono::duration<double,std::milli>(Clock::now()-e.requested).count();
                        if(!e.pinned.empty())e.owner->page_cache_owner()->clear_pins();e.pinned.clear();}
                    else if(result==0u){++e.cache_misses;e.invalidate("pending");return true;}
                    else if(result==2u)e.probe_root=e.parallel_work[4];
                    else throw std::runtime_error("cached seed lookup rejected");
                }else{
                    e.max_active_workers=std::max(e.max_active_workers,e.parallel_work[1]);e.max_batched_requests=std::max(e.max_batched_requests,e.parallel_work[0]);e.hash_deferrals+=e.parallel_work[2];e.local_processed+=e.parallel_work[5];
                    if(e.parallel_work[0]>256u)throw std::runtime_error("parallel demand capacity exceeded");
                    e.requests.clear();for(uint32_t i=0;i<e.parallel_work[0];++i)e.requests.emplace_back(e.parallel_work[16u+i*2u],e.parallel_work[17u+i*2u]);
                    e.cursor=e.status[4]!=invalid?std::min(e.status[4],e.dispatch_end):e.dispatch_end;
                }
            }
            if(e.state!="pending"&&e.state!="probing"&&!e.ready)return true;
            if(e.status[3])throw std::runtime_error("hover GPU query rejected: "+std::to_string(e.status[3]));
            if(!e.probe_pending&&e.status[7]&&e.status[0]==e.status[1]){e.component_complete=e.parallel;e.ready=true;e.state="ready";e.elapsed_ms=std::chrono::duration<double,std::milli>(Clock::now()-e.began).count();e.owner->page_cache_owner()->clear_pins();e.pinned.clear();}
        }
        if(e.ready)break;
        const auto cache=e.owner->page_cache_owner();
        if(!e.ready&&(e.state=="pending"||e.state=="probing")){
            if(Clock::now()-e.began>std::chrono::seconds(60))throw std::runtime_error("bounded hover query deadline exceeded");
            if(e.parallel){
                if(e.probe_pending&&e.probe_root!=invalid){
                    if(!e.pinned.empty())cache->clear_pins();e.pinned={e.probe_root};
                    if(cache->required_pin_blocks(e.pinned)>cache->pin_limit_blocks()||!cache->pin_roots(e.pinned))throw std::runtime_error("cached seed Page admission rejected");
                    ++e.misses;e.probe_root=invalid;
                }else if(!e.probe_pending)e.prepare_parallel(neighbors);
            }else if(e.status[4]!=invalid){
                const bool topology_missing=(e.status[4]&0x80000000u)!=0u;
                const uint32_t root=e.status[4]&0x7fffffffu;
                if(topology_missing)++e.topology_demands;else ++e.misses;
                if(e.head_pins!=e.status[1]){cache->clear_pins();e.pinned.clear();e.head_pins=e.status[1];}
                const auto topo_begin=Clock::now();
                if(!e.prepare_topology(root,neighbors))throw std::runtime_error(e.error);
                e.topology_us+=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-topo_begin).count();
                if(std::find(e.pinned.begin(),e.pinned.end(),root)==e.pinned.end())e.pinned.push_back(root);
                if(e.pinned.size()>16||cache->required_pin_blocks(e.pinned)>cache->pin_limit_blocks())throw std::runtime_error("bounded Page dependency admission rejected");
                // Optional bounded source-neighbor prefetch. Admission for each
                // extra root is checked before it can consume residency.
                for(int edge=0;edge<3&&e.pinned.size()<16;++edge){const int next=neighbors[root][edge];
                    if(next<0||std::find(e.pinned.begin(),e.pinned.end(),uint32_t(next))!=e.pinned.end())continue;
                    e.pinned.push_back(uint32_t(next));
                    if(cache->required_pin_blocks(e.pinned)>cache->pin_limit_blocks())e.pinned.pop_back();
                }
                const auto pin_begin=Clock::now();
                if(!cache->pin_roots(e.pinned))throw std::runtime_error("bounded Page pin admission rejected");
                e.page_us+=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-pin_begin).count();
            }
            const auto page_begin=Clock::now();
            if(!e.compact_active&&!cache->prepare_active())throw std::runtime_error("Page residency preparation failed");
            e.page_us+=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-page_begin).count();
            const auto submit_begin=Clock::now();
            glUseProgram(e.compute);e.bind(e.owner->view());
            uu(e.compute,"capacity",max_leaves);uu(e.compute,"edge_capacity",max_edges);uu(e.compute,"hash_capacity",hash_capacity);uu(e.compute,"topology_capacity",topology_capacity);uu(e.compute,"seed_facet",e.facet);uu(e.compute,"dispatch_nodes",4096);
            const auto& idx=geometry.its.indices[e.facet];const Vec3f a=geometry.its.vertices[idx[0]],b=geometry.its.vertices[idx[1]],c=geometry.its.vertices[idx[2]];
            std::array<float,2> bary{};
            if(!seed_barycentrics({a[0],a[1],a[2]},{b[0],b[1],b[2]},{c[0],c[1],c[2]},
                {e.hit[0],e.hit[1],e.hit[2]},bary))throw std::runtime_error("degenerate or nonfinite source seed");
            glUniform2f(glGetUniformLocation(e.compute,"seed_bary"),bary[0],bary[1]);
            ui(e.compute,"clip_active",clip.head<3>().squaredNorm()>0.f);glUniform4fv(glGetUniformLocation(e.compute,"clip_plane"),1,clip.data());
            GLuint groups=1u;
            if(e.parallel){
                e.dispatch_end=std::min(e.status[0],e.cursor+128u);
                uu(e.compute,"local_steps",e.local_steps);uu(e.compute,"known_count",e.status[0]);uu(e.compute,"work_begin",e.cursor);uu(e.compute,"work_end",e.dispatch_end);e.fence_is_index=e.compact_active&&!e.compact_index_ready;uu(e.compute,"query_mode",e.fence_is_index?2u:(e.probe_pending?1u:0u));
                e.fence_is_probe=e.probe_pending;
                if(!e.probe_pending){glBindBuffer(GL_SHADER_STORAGE_BUFFER,e.buffers[3]);glBufferSubData(GL_SHADER_STORAGE_BUFFER,16,4,&invalid);groups=std::max(1u,(e.dispatch_end-e.cursor+63u)/64u);}
                if(e.fence_is_index)groups=std::max(1u,(e.compact_roots+63u)/64u);
                const std::array<uint32_t,16> zero{};glBindBuffer(GL_SHADER_STORAGE_BUFFER,e.buffers[5]);glBufferSubData(GL_SHADER_STORAGE_BUFFER,0,sizeof(zero),zero.data());
            }
            glQueryCounter(e.timers[0],GL_TIMESTAMP);glDispatchCompute(groups,1,1);glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT|GL_BUFFER_UPDATE_BARRIER_BIT);glQueryCounter(e.timers[1],GL_TIMESTAMP);e.fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);glFlush();++e.dispatches;
            e.submit_us+=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-submit_begin).count();
            if(!e.fence)throw std::runtime_error("hover fence allocation failed");
            if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("hover submission GL error");
        } else break;
        } while(Clock::now()<slice_end);
        if(e.ready){
            glUseProgram(e.compute);e.bind(e.owner->view());
            glUseProgram(e.contour);const auto& camera=wxGetApp().plater()->get_camera();
            const Matrix4f view=(camera.get_view_matrix()*transform).matrix().cast<float>(),projection=camera.get_projection_matrix().matrix().cast<float>();
            glUniformMatrix4fv(glGetUniformLocation(e.contour,"view_model_matrix"),1,GL_FALSE,view.data());glUniformMatrix4fv(glGetUniformLocation(e.contour,"projection_matrix"),1,GL_FALSE,projection.data());
            ui(e.contour,"clip_active",clip.head<3>().squaredNorm()>0.f);glUniform4fv(glGetUniformLocation(e.contour,"clip_plane"),1,clip.data());
            if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("hover contour setup GL error");
            glBindVertexArray(e.vao);glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LEQUAL);glDepthMask(GL_FALSE);glDrawArrays(GL_LINES,0,GLsizei(e.status[2]*2u));++e.draws;
        }
        const auto gl_error=glGetError();if(gl_error!=GL_NO_ERROR)throw std::runtime_error("hover GL error "+std::to_string(gl_error));
    }catch(const std::exception& failure){e.reject(failure.what());}
    return true;
}
}
#endif
