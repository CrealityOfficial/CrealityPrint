#pragma once
#include <cstdint>
namespace Slic3r::GUI::PageHoverTest::large_oracle {
// Indexed SIZE zero is the BindBufferBase whole-store sentinel. A positive
// query does not identify which bind API was called (resizing can change it).
inline bool cpu_page_gpu_probe_buffer_range(int64_t buffer,int64_t start,int64_t indexed_size,
                                            int64_t storage,int64_t& effective_size) noexcept {
    effective_size=0;
    if(buffer<=0||start<0||indexed_size<0||storage<=0||start>storage)return false;
    if(indexed_size==0){if(start!=0)return false;effective_size=storage;return true;}
    if(indexed_size>storage-start)return false;
    effective_size=indexed_size;return true;
}
}
