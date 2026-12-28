#pragma once
#include <algorithm>
#include <cstdint>
#include <stdexcept>

namespace Slic3r::GUI::PageHoverTest {
struct BlockWindow {
    uint32_t begin=0,end=0,max_blocks=0,deadline_ms=180000;
    static BlockWindow whole(uint32_t total) {
        if(!total)throw std::invalid_argument("empty block source");
        return {0,total,0,180000};
    }
    static BlockWindow bounded(uint32_t total,uint32_t first,uint32_t count,uint32_t blocks,uint32_t ms) {
        if(!count || first>=total || count>total-first || !blocks || blocks>64 || !ms || ms>30000)
            throw std::invalid_argument("invalid native block window range/count/deadline");
        return {first,first+count,blocks,ms};
    }
    uint32_t batch_limit(uint64_t completed,uint32_t capacity)const {
        return max_blocks?uint32_t(std::min<uint64_t>(capacity,completed>=max_blocks?0:max_blocks-completed)):capacity;
    }
    uint32_t processed(uint32_t next)const {
        if(next<begin || next>end)throw std::invalid_argument("block progress outside window");
        return next-begin;
    }
};
}
