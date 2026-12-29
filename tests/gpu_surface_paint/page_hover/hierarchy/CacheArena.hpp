#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

namespace Slic3r::GUI::PageHoverTest {
// Host suballocation only. The owner charges one GPU allocation for the full
// capacity and waits for every prior GPU use before releasing/reusing a slice.
class CacheArena {
public:
    static constexpr uint64_t capacity_bytes=8u*1024u*1024u;
    static constexpr uint64_t maximum_capacity_bytes=128u*1024u*1024u;
    static constexpr uint32_t max_entries=4096;
    struct Allocation {
        uint32_t slot=0;
        uint64_t generation=0,offset=0,bytes=0,span_bytes=0;
    private:
        const CacheArena* owner=nullptr;
        friend class CacheArena;
    };

    explicit CacheArena(uint64_t alignment,uint64_t capacity=capacity_bytes):m_alignment(alignment),m_capacity(capacity) {
        if(!capacity||capacity>maximum_capacity_bytes)throw std::invalid_argument("cache arena capacity");
        if(!alignment||alignment>capacity)throw std::invalid_argument("cache arena alignment");
        m_allocations.resize(max_entries);
        m_free.reserve(size_t(max_entries)+1u);
        m_free.push_back({0,capacity});
    }
    CacheArena(const CacheArena&)=delete;
    CacheArena& operator=(const CacheArena&)=delete;
    CacheArena(CacheArena&&)=delete;
    CacheArena& operator=(CacheArena&&)=delete;

    std::optional<Allocation> try_allocate(uint64_t bytes) {
        if(!bytes)throw std::invalid_argument("zero cache arena allocation");
        if(bytes>m_capacity||m_live_entries==max_entries)return std::nullopt;
        const auto remainder=bytes%m_alignment;
        const auto padding=remainder?m_alignment-remainder:0;
        if(padding>m_capacity-bytes)return std::nullopt;
        const auto span=bytes+padding;
        auto range=std::find_if(m_free.begin(),m_free.end(),[&](const Range& value){return value.bytes>=span;});
        if(range==m_free.end())return std::nullopt;
        if(m_next_generation==std::numeric_limits<uint64_t>::max())throw std::overflow_error("cache arena ticket generation");
        uint32_t slot=0;
        while(slot<max_entries&&m_allocations[slot].generation)++slot;
        if(slot==max_entries)throw std::logic_error("cache arena metadata accounting");
        Allocation result;
        result.slot=slot;result.generation=m_next_generation++;result.offset=range->offset;
        result.bytes=bytes;result.span_bytes=span;result.owner=this;
        if(range->bytes==span)m_free.erase(range);
        else {range->offset+=span;range->bytes-=span;}
        m_allocations[slot]=result;
        m_live_bytes+=bytes;m_reserved_bytes+=span;++m_live_entries;
        return result;
    }

    void release(const Allocation& allocation) {
        if(allocation.owner!=this||allocation.slot>=max_entries||!allocation.generation)
            throw std::invalid_argument("foreign cache arena ticket");
        const auto& current=m_allocations[allocation.slot];
        if(current.generation!=allocation.generation||current.offset!=allocation.offset||
           current.bytes!=allocation.bytes||current.span_bytes!=allocation.span_bytes)
            throw std::invalid_argument("stale or altered cache arena ticket");
        auto next=std::lower_bound(m_free.begin(),m_free.end(),allocation.offset,
            [](const Range& value,uint64_t offset){return value.offset<offset;});
        if(next!=m_free.begin()&&(next-1)->offset+(next-1)->bytes==allocation.offset) {
            auto previous=next-1;previous->bytes+=allocation.span_bytes;
            if(next!=m_free.end()&&previous->offset+previous->bytes==next->offset) {
                previous->bytes+=next->bytes;m_free.erase(next);
            }
        } else if(next!=m_free.end()&&allocation.offset+allocation.span_bytes==next->offset) {
            next->offset=allocation.offset;next->bytes+=allocation.span_bytes;
        } else {
            if(m_free.size()==size_t(max_entries)+1u)throw std::logic_error("cache arena free range capacity");
            m_free.insert(next,{allocation.offset,allocation.span_bytes});
        }
        m_live_bytes-=allocation.bytes;m_reserved_bytes-=allocation.span_bytes;--m_live_entries;
        m_allocations[allocation.slot]={};
    }

    uint64_t alignment()const noexcept{return m_alignment;}
    uint64_t capacity()const noexcept{return m_capacity;}
    uint64_t live_bytes()const noexcept{return m_live_bytes;}
    uint64_t reserved_bytes()const noexcept{return m_reserved_bytes;}
    uint64_t free_bytes()const noexcept{return m_capacity-m_reserved_bytes;}
    uint32_t live_entries()const noexcept{return m_live_entries;}
    size_t free_range_count()const noexcept{return m_free.size();}
private:
    struct Range {uint64_t offset,bytes;};
    uint64_t m_alignment,m_capacity,m_next_generation=1,m_live_bytes=0,m_reserved_bytes=0;
    uint32_t m_live_entries=0;
    std::vector<Allocation> m_allocations;
    std::vector<Range> m_free;
};
}
