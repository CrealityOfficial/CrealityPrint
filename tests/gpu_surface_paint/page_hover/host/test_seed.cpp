#include "../SeedBarycentrics.hpp"
#include <iostream>
#include <limits>
#include <stdexcept>
using Slic3r::GUI::PageHoverTest::seed_barycentrics;
int main(){
    try {
        std::array<float,2> result{};
        const auto require=[](bool ok,const char* text){if(!ok)throw std::runtime_error(text);};
        require(seed_barycentrics({0,0,0},{1,0,0},{0,1,0},{.25f,.375f,0},result),"ordinary seed rejected");
        require(result[0]==.25f&&result[1]==.375f,"ordinary seed differs");
        for(float width:{1e-4f,1e-12f,1e-30f}){
            require(seed_barycentrics({0,0,0},{1,0,0},{1,width,0},{.5f,width*.25f,0},result),"valid thin triangle rejected");
            require(std::abs(result[0]-.25f)<1e-6f&&std::abs(result[1]-.25f)<1e-6f,"thin seed differs");
            require(seed_barycentrics({0,0,0},{0,0,1},{0,width,1},{0,width*.25f,.5f},result),"rotated thin triangle rejected");
            require(std::abs(result[0]-.25f)<1e-6f&&std::abs(result[1]-.25f)<1e-6f,"rotated thin seed differs");
        }
        require(!seed_barycentrics({0,0,0},{1,0,0},{2,0,0},{.5f,0,0},result),"degenerate seed accepted");
        require(!seed_barycentrics({0,0,0},{1,0,0},{0,1,0},{std::numeric_limits<float>::infinity(),0,0},result),"nonfinite seed accepted");
        std::cout<<"page_hover host seed: passed\n";return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
