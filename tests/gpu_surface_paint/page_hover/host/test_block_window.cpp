#include "../hierarchy/BlockWindow.hpp"
#include <iostream>
#include <stdexcept>
using Slic3r::GUI::PageHoverTest::BlockWindow;
static void check(bool value) { if (!value) throw std::runtime_error("block window assertion"); }
int main() {
    try {
        const auto all=BlockWindow::whole(1000);
        check(all.begin==0 && all.end==1000 && all.max_blocks==0 && all.deadline_ms==180000);
        const auto w=BlockWindow::bounded(1000,768,232,64,30000);
        check(w.begin==768 && w.end==1000 && w.batch_limit(0,16)==16);
        check(w.batch_limit(63,16)==1 && w.batch_limit(64,16)==0);
        check(w.processed(768)==0 && w.processed(782)==14 && w.processed(1000)==232);
        const auto rejects=[](uint32_t begin,uint32_t count,uint32_t blocks,uint32_t ms) {
            try { (void)BlockWindow::bounded(1000,begin,count,blocks,ms);return false; }
            catch(const std::invalid_argument&) { return true; }
        };
        check(rejects(1000,1,64,30000) && rejects(UINT32_MAX,2,64,30000));
        check(rejects(0,0,64,30000) && rejects(900,101,64,30000));
        check(rejects(0,1,0,30000) && rejects(0,1,65,30000));
        check(rejects(0,1,1,0) && rejects(0,1,1,30001));
        bool rejected=false;try{(void)w.processed(767);}catch(const std::invalid_argument&){rejected=true;}check(rejected);
        std::cout<<"block window range/count/deadline guards passed\n";
        return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
