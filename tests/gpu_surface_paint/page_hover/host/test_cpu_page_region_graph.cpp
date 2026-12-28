#include "../hierarchy/CpuPageRegionGraphReplay.hpp"
#include <iostream>
int main()try {
    Slic3r::SurfacePaintHostMemoryScope scope(128ull<<20);
    Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay::run();
    if(!scope.valid)throw std::runtime_error("region graph invalid joint Host accounting");
    std::cout<<"Region graph reuse: exact queries, guards, depths, cancellation, memory passed\n";
    return 0;
}catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
