#pragma once
#include "CpuSparseCore.hpp"
#include <glad/gl.h>
#include <algorithm>
#include <cstring>
#include <functional>
#include <chrono>

namespace Slic3r::GUI::PageHoverTest::cpu_sparse {
// Borrowed compact StoreProjection only. The owner certifies both generation
// and resource identity; no archived/XML snapshot or selector is a data source.
struct Buffers {
    GLuint labels=0, mixed=0, head=0, tail=0;
    uint64_t label_bytes=0, mixed_bytes=0, group_bytes=0, split_bytes=0;
    uint32_t roots=0;
};
struct ReadCosts {
    uint64_t calls=0, bytes=0, root_hits=0, group_hits=0, misses=0, evictions=0;
    double wall_ms=0;
};
class GlSource final : public Source {
    using Time = std::chrono::steady_clock;
    struct Slot { uint64_t page=UINT64_MAX, age=0; SurfacePaintHostVector<uint8_t> bytes; };
    // Payload: 4 MiB labels + 10 MiB groups; mixed directory shares the 16 MiB
    // source-content cap. Oversize directories reduce available group slots.
    static constexpr uint64_t CacheCap=16ull<<20, RootPage=32ull<<10, GroupPage=64ull<<10;
    Buffers b;
    std::function<void()> validate, progress;
    std::function<Link(uint32_t,uint32_t)> link;
    SurfacePaintHostVector<std::array<uint32_t,2>> directory;
    SurfacePaintHostVector<Slot> roots, groups;
    uint64_t age=0,check_count=0;
    void physical(GLuint name,uint64_t offset,uint64_t size,void* out) {
        progress();validate();
        GLint64 capacity=0; glBindBuffer(GL_COPY_READ_BUFFER,name);
        glGetBufferParameteri64v(GL_COPY_READ_BUFFER,GL_BUFFER_SIZE,&capacity);
        if(!name || capacity<0 || offset>uint64_t(capacity) || size>uint64_t(capacity)-offset)
            throw std::runtime_error("CPU sparse source buffer range");
        const auto began=Time::now();
        glGetBufferSubData(GL_COPY_READ_BUFFER,GLintptr(offset),GLsizeiptr(size),out);
        costs.wall_ms+=std::chrono::duration<double,std::milli>(Time::now()-began).count();
        ++costs.calls;costs.bytes+=size;
        if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("CPU sparse source read failed");
        validate();progress();
    }
    const uint8_t* page(bool root,uint64_t offset) {
        auto& slots=root?roots:groups;
        const uint64_t page_size=root?RootPage:GroupPage, id=offset/page_size;
        for(auto& slot:slots)if(slot.page==id) {
            slot.age=++age;if(root)++costs.root_hits;else ++costs.group_hits;
            return slot.bytes.data()+offset%page_size;
        }
        ++costs.misses;
        auto& slot=*std::min_element(slots.begin(),slots.end(),[](const Slot& a,const Slot& c){return a.age<c.age;});
        if(slot.page!=UINT64_MAX)++costs.evictions;
        const uint64_t start=id*page_size, total=root?b.label_bytes:b.group_bytes;
        const uint64_t count=std::min(page_size,total-start);
        // Reserve the full page once. Growing a previously partial page with
        // resize alone may overallocate (e.g. 48,000 -> 72,000 for a 64KiB page).
        slot.bytes.reserve(size_t(page_size));
        slot.bytes.resize(size_t(count));
        if(root)physical(b.labels,start,count,slot.bytes.data());
        else {
            const uint64_t first=start<b.split_bytes?std::min(count,b.split_bytes-start):0;
            if(first)physical(b.head,start,first,slot.bytes.data());
            if(count>first)physical(b.tail,start+first-b.split_bytes,count-first,slot.bytes.data()+first);
        }
        slot.page=id;slot.age=++age;
        return slot.bytes.data()+offset%page_size;
    }
public:
    uint64_t cached_source_capacity_bytes()const {
        uint64_t bytes=directory.capacity()*sizeof(directory.front());
        for(const auto& slot:roots)bytes+=slot.bytes.capacity();
        for(const auto& slot:groups)bytes+=slot.bytes.capacity();
        return bytes;
    }
    static std::pair<uint64_t,uint64_t> cache_slots(uint64_t labels,uint64_t mixed) {
        if(!labels||mixed>CacheCap-RootPage-GroupPage)throw std::runtime_error("CPU sparse source cache cap");
        const auto root_slots=std::min({uint64_t(128),(labels+RootPage-1)/RootPage,(CacheCap-mixed-GroupPage)/RootPage});
        const auto group_slots=std::min(uint64_t(160),(CacheCap-mixed-root_slots*RootPage)/GroupPage);
        return {root_slots,group_slots};
    }
    ReadCosts local_costs;
    ReadCosts& costs;
    GlSource(Buffers buffers,std::function<void()> identity_check,std::function<void()> bounded_progress,
             std::function<Link(uint32_t,uint32_t)> neighbor,ReadCosts* collector=nullptr)
      :b(buffers),validate(std::move(identity_check)),progress(std::move(bounded_progress)),link(std::move(neighbor)),
       costs(collector?*collector:local_costs) {
        if(!b.roots || b.label_bytes<b.roots || b.mixed_bytes%8 || b.group_bytes%16 || b.split_bytes%16 ||
           b.split_bytes>b.group_bytes || b.group_bytes/16>=0x80000000ull || b.mixed_bytes>CacheCap-RootPage-GroupPage)
            throw std::runtime_error("CPU sparse compact source layout");
        progress();validate();
        directory.resize(size_t(b.mixed_bytes/8));
        if(b.mixed_bytes)physical(b.mixed,0,b.mixed_bytes,directory.data());
        uint64_t comparisons=0;
        std::sort(directory.begin(),directory.end(),[&](const auto& a,const auto& c){
            if((comparisons++&4095)==0)progress();return a<c;
        });
        for(size_t i=0;i<directory.size();++i) {
            const auto& entry=directory[i];
            if(entry[0]>=b.roots || !(entry[1]&0x80000000u) || (entry[1]&0x7fffffffu)>=group_count() ||
               (i && directory[i-1][0]==entry[0]))throw std::runtime_error("CPU sparse mixed directory invalid");
            if((i&4095)==0)progress();
        }
        const auto slots=cache_slots(b.label_bytes,b.mixed_bytes);
        roots.resize(size_t(slots.first));groups.resize(size_t(slots.second));
    }
    uint32_t facets()const override{return b.roots;}
    uint32_t group_count()const override{return uint32_t(b.group_bytes/16);}
    uint32_t root_token(uint32_t root)override {
        if(root>=b.roots)throw std::runtime_error("CPU sparse root range");
        const uint32_t label=*page(true,root);
        if(label<=64)return label;
        if(label!=255)throw std::runtime_error("CPU sparse root label invalid");
        const auto it=std::lower_bound(directory.begin(),directory.end(),root,[](const auto& row,uint32_t value){return row[0]<value;});
        if(it==directory.end() || (*it)[0]!=root)throw std::runtime_error("CPU sparse mixed root missing");
        return (*it)[1];
    }
    std::array<uint32_t,4> children(uint32_t group)override {
        if(group>=group_count())throw std::runtime_error("CPU sparse group range");
        std::array<uint32_t,4> result{};std::memcpy(result.data(),page(false,uint64_t(group)*16),16);return result;
    }
    Link neighbor(uint32_t root,uint32_t edge)override{return link(root,edge);}
    void check()override{if((check_count++&255u)==0)progress();}
};
}
