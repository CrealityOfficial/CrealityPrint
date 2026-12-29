#pragma once
#include <cstdint>
namespace Slic3r::GUI::PageHoverTest::large_oracle {
// Pure admission state. It belongs to the context/process, not a producer.
struct CpuPageGpuProbeRetirementPolicy {
    uint64_t bytes=0;uint32_t objects=0;bool valid=true;
    bool can_admit()const noexcept{return valid&&objects==0&&bytes==0;}
    bool adopt(uint32_t count,uint64_t charge)noexcept {
        // Even a poisoned owner must accept already-existing reference names;
        // poisoning prevents NEW allocation, not transfer of existing debt.
        if(objects>32u||bytes>(32ull<<20)||count>32u-objects||charge>(32ull<<20)-bytes){valid=false;return false;}
        objects+=count;bytes+=charge;return true;
    }
    bool finish(bool reliably_drained,bool all_deleted)noexcept {
        if(!valid||!reliably_drained||!all_deleted)return false;bytes=0;objects=0;return true;
    }
};
}
