#include "../hierarchy/BlockRefinement.hpp"
#include <iostream>
#include <stdexcept>
using Slic3r::GUI::PageHoverTest::BlockRefinement;
void check(bool v){if(!v)throw std::runtime_error("refinement partition mismatch");}
int main(){
    try {
    BlockRefinement r(256);
    check(r.count_at(256,1000)==256);
    r.split(256,256);
    check(r.count_at(256,1000)==128 && r.count_at(384,1000)==128);
    r.split(256,128);
    check(r.count_at(256,1000)==64 && r.count_at(320,1000)==64);
    check(r.count_at(384,1000)==128 && r.count_at(512,1000)==256);
    check(r.count_at(768,1000)==232);
    r.split(768,232);r.split(768,116);r.split(768,58);r.split(768,29);
    check(r.count_at(768,1000)==14 && r.count_at(782,1000)==15);
    uint32_t cursor=0;while(cursor<1000){const auto n=r.count_at(cursor,1000);check(n>0);cursor+=n;}check(cursor==1000);
    bool rejected=false;try{r.split(256,128);}catch(const std::exception&){rejected=true;}check(rejected);
    rejected=false;try{r.split(256,1);}catch(const std::exception&){rejected=true;}check(rejected);
    std::cout<<"block refinement: deterministic coverage and recursive split passed\n";
    return 0;
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
