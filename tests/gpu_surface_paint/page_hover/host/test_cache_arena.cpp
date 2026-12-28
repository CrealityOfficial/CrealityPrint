#if __has_include("../hierarchy/CacheArena.hpp")
#include "../hierarchy/CacheArena.hpp"
#define CACHE_ARENA_PRESENT 1
#endif
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

static void require(bool value,const char* message) {if(!value)throw std::runtime_error(message);}
template<class F> static void rejects(F action) {
    bool rejected=false;try{action();}catch(const std::exception&){rejected=true;}
    require(rejected,"invalid arena operation accepted");
}
int main() {
    try {
#ifndef CACHE_ARENA_PRESENT
        require(false,"cache arena is not implemented");
#else
        using Slic3r::GUI::PageHoverTest::CacheArena;
        constexpr auto capacity=CacheArena::capacity_bytes;
        rejects([]{CacheArena invalid(0);});
        rejects([&]{CacheArena invalid(capacity+1);});
        rejects([]{CacheArena invalid(std::numeric_limits<uint64_t>::max());});
        CacheArena arena(256);
        std::vector<CacheArena::Allocation> tiny;
        for(size_t i=0;i<2000;++i) {
            auto allocation=arena.try_allocate(32);require(bool(allocation),"2000 tiny cache entries must fit");
            require(allocation->offset==i*256&&allocation->bytes==32&&allocation->span_bytes==256,"aligned slice or logical size differs");
            tiny.push_back(*allocation);
        }
        require(arena.live_entries()==2000&&arena.live_bytes()==64000&&arena.reserved_bytes()==512000,"tiny entry accounting differs");
        require(arena.free_bytes()+arena.reserved_bytes()==capacity,"fixed storage conservation");
        for(const auto& allocation:tiny)arena.release(allocation);
        require(arena.live_entries()==0&&arena.live_bytes()==0&&arena.free_bytes()==capacity&&arena.free_range_count()==1,"released spans did not coalesce");
        rejects([&]{arena.release(tiny.front());});
        rejects([&]{arena.try_allocate(0);});
        require(!arena.try_allocate(std::numeric_limits<uint64_t>::max()),"oversized logical allocation overflowed");
        require(!arena.try_allocate(capacity+1),"capacity increased implicitly");

        CacheArena metadata(1);
        std::vector<CacheArena::Allocation> all;
        for(size_t i=0;i<CacheArena::max_entries;++i) {
            const auto allocation=metadata.try_allocate(32);require(bool(allocation),"4096 entry metadata bound is too small");all.push_back(*allocation);
        }
        require(!metadata.try_allocate(32)&&metadata.live_entries()==4096,"metadata capacity admission damaged existing entries");
        const auto old=all[17];metadata.release(old);
        const auto replacement=metadata.try_allocate(32);require(bool(replacement),"freed entry was not reusable");
        require(replacement->slot==old.slot&&replacement->offset==old.offset&&replacement->generation!=old.generation,"reused ticket lacks generation");
        rejects([&]{metadata.release(old);});
        auto altered=*replacement;altered.bytes=16;rejects([&]{metadata.release(altered);});
        CacheArena foreign(1);rejects([&]{foreign.release(*replacement);});
        require(metadata.live_entries()==4096,"rejected ticket released a current entry");

        CacheArena fragmented(256);
        const auto quarter=capacity/4;
        const auto a=fragmented.try_allocate(quarter),b=fragmented.try_allocate(quarter),
                   c=fragmented.try_allocate(quarter),d=fragmented.try_allocate(quarter);
        require(a&&b&&c&&d&&!fragmented.try_allocate(32),"exact exhaustion differs");
        fragmented.release(*b);fragmented.release(*d);
        require(fragmented.free_bytes()==capacity/2&&!fragmented.try_allocate(capacity/2),"fragmented ranges were treated as contiguous");
        fragmented.release(*c);
        const auto merged=fragmented.try_allocate(3*quarter);
        require(merged&&merged->offset==quarter,"both-neighbor free coalescing failed");
        fragmented.release(*merged);fragmented.release(*a);
        require(fragmented.free_bytes()==capacity&&fragmented.free_range_count()==1,"full coalescence differs");
        const auto full=fragmented.try_allocate(capacity);
        require(full&&full->offset==0&&!fragmented.try_allocate(32),"whole arena capacity differs");

        CacheArena non_power_of_two(12);
        const auto first=non_power_of_two.try_allocate(32),second=non_power_of_two.try_allocate(32);
        require(first&&second&&first->span_bytes==36&&second->offset==36,"alignment incorrectly assumes power of two");
        non_power_of_two.release(*second);non_power_of_two.release(*first);
        require(non_power_of_two.free_bytes()==capacity,"alignment padding leaked");
        CacheArena one_slot(capacity);
        const auto minimum=one_slot.try_allocate(32);
        require(minimum&&minimum->bytes==32&&minimum->span_bytes==capacity&&!one_slot.try_allocate(32),"maximum valid alignment overflowed");

        constexpr uint64_t remaining=32u*1024u*1024u-18575080u;
        CacheArena complete(256,remaining);
        require(complete.capacity()==remaining&&complete.free_bytes()==remaining,"custom capacity not accounted");
        const auto complete_group=complete.try_allocate(10890344);
        require(complete_group&&complete_group->span_bytes==10890496,"complete group layout did not fit");
        complete.release(*complete_group);
        require(complete.free_bytes()==remaining&&complete.free_range_count()==1,"custom capacity did not fully recover");
        CacheArena odd(256,1025);
        const auto almost=odd.try_allocate(1023);
        require(almost&&almost->span_bytes==1024&&odd.free_bytes()==1&&!odd.try_allocate(1),"padding exceeded custom capacity");
        odd.release(*almost);
        require(odd.free_bytes()==1025,"padding was not returned");
        CacheArena exact(1,1025);
        const auto entire=exact.try_allocate(1025);
        require(entire&&!exact.try_allocate(1),"custom capacity boundary failed");
        exact.release(*entire);
        require(!exact.try_allocate(1026)&&exact.free_bytes()==1025,"past capacity accepted");
        constexpr uint64_t maximum=128u*1024u*1024u;
        CacheArena max_arena(maximum,maximum);
        const auto max_allocation=max_arena.try_allocate(1);
        require(max_allocation&&max_allocation->span_bytes==maximum,"maximum capacity or alignment rejected");
        max_arena.release(*max_allocation);
        require(max_arena.free_bytes()==maximum,"maximum capacity not recovered");
        rejects([&]{CacheArena invalid(1,0);});
        rejects([&]{CacheArena invalid(1,maximum+1);});
        rejects([&]{CacheArena invalid(1026,1025);});
#endif
        std::cout<<"cache arena: alignment,4096 entries,fragmentation,coalescing,ticket ownership passed\n";
        return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
