#include "../hierarchy/ComponentDirectory.hpp"
#include <iostream>
#include <stdexcept>
using namespace Slic3r::GUI::PageHoverTest;
void require(bool value) { if (!value) throw std::runtime_error("component directory regression"); }
int main() {
    ComponentDirectory d(8461756);
    const auto id=d.locate(1141818);
    require(d.at(id).begin==1141760 && d.at(id).count==256);
    d.split(id);
    const auto a=d.locate(1141818),b=d.locate(1141999);
    require(a!=b && d.at(a).count==128 && d.at(b).count==128);
    require(d.at(a).begin==1141760 && d.at(b).begin==1141888);
    d.bind_nodes(a,1075);
    require(d.at(a).visited_words==34 && d.visited_words()==34);
    d.bind_nodes(a,1075);
    bool rejected=false;
    try { d.bind_nodes(a,1076); } catch(const std::runtime_error&) { rejected=true; }
    require(rejected);
    rejected=false;try {d.split(a);}catch(const std::runtime_error&){rejected=true;}require(rejected);
    const auto tail=d.locate(8461755);
    require(d.at(tail).begin+d.at(tail).count==8461756);
    rejected=false;try {d.locate(8461756);}catch(const std::runtime_error&){rejected=true;}require(rejected);
    ComponentDirectory one(1);rejected=false;
    try{one.split(one.locate(0));}catch(const std::runtime_error&){rejected=true;}require(rejected);
    ComponentDirectory cap(8461756,1);cap.locate(0);rejected=false;
    try{cap.locate(256);}catch(const std::runtime_error&){rejected=true;}require(rejected);
    std::cout<<"component directory passed\n";
}
