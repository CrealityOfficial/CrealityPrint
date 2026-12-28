#include "../hierarchy/CpuPageQueryProfileReplay.hpp"
#include <iostream>
int main()try {
    Slic3r::SurfacePaintHostMemoryScope scope(128ull<<20);
    Slic3r::GUI::PageHoverTest::cpu_sparse::profile_replay::run();
    if(!scope.valid)throw std::runtime_error("query profile fixture invalid Host ownership");
    std::cout<<"Query phase and predicate profiling: exact on/off equality, cancellation, disabled clocks passed\n";
    return 0;
}catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
