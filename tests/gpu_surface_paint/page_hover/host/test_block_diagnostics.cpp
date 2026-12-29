#include "../hierarchy/BlockDiagnostics.hpp"
#include "../hierarchy/BlockBudget.hpp"
#include <iostream>
#include <stdexcept>
using namespace Slic3r::GUI::PageHoverTest;
static void check(bool v) { if(!v)throw std::runtime_error("block diagnostics assertion"); }
static BlockAttempt attempt(uint32_t root,uint32_t error=0) {
    BlockAttempt a;a.begin=root;a.count=4;a.status={2,1,error,1,8,12,76,3};return a;
}
int main() {
    try {
        BlockDiagnosticLedger baseline;
        baseline.bind_identity({11,22});
        std::array<BlockAttempt,3> rows={attempt(0),attempt(4,0x10008),attempt(8)};
        baseline.complete_batch(rows.data(),rows.size(),false);
        check(baseline.size()==3 && baseline.at(0).disposition==BlockDisposition::accepted);
        check(baseline.at(1).disposition==BlockDisposition::failed);
        check(baseline.at(2).disposition==BlockDisposition::discarded);
        check(baseline.totals().attempted_roots==12 && baseline.totals().accepted_roots==4);
        check(baseline.totals().discarded_leaves==8 && baseline.totals().failures==1);
        BlockDiagnosticLedger retained;
        retained.bind_identity({11,22});
        retained.complete_batch(rows.data(),rows.size(),true);
        check(retained.at(2).retained && retained.at(2).disposition==BlockDisposition::discarded);
        bool changed=false;try{retained.bind_identity({11,23});}catch(const std::runtime_error&){changed=true;}
        check(changed && retained.size()==3);
        BlockDiagnosticCache cache;
        BlockBudget bytes(128);
        const auto lease=bytes.reserve(76);
        cache.remember(8,4,77,76,lease,2);
        const auto* found=cache.find(8,4);
        check(found && found->buffer==77 && found->bytes==76 && found->lease==lease);
        check(!cache.find(8,2) && cache.live_bytes()==76);
        retained.replay(*found,rows[2].status);
        check(retained.totals().attempted_roots==12 && retained.totals().replayed_roots==4);
        check(retained.totals().accepted_roots==8 && cache.live_bytes()==76 && bytes.live_bytes()==76);
        bytes.retire(found->lease,7);
        check(bytes.live_bytes()==76 && bytes.retired_bytes()==76);
        bytes.collect(6);check(bytes.live_bytes()==76);
        bytes.collect(7);check(bytes.live_bytes()==0);
        bool duplicate=false;try{cache.remember(8,4,78,76,100,2);}catch(const std::runtime_error&){duplicate=true;}
        check(duplicate && cache.live_bytes()==76);
        check(block_diagnostic_batch_slots(4*1024*1024,1024*1024,1024*1024,16)==3);
        check(block_diagnostic_batch_slots(2*1024*1024-1,1024*1024,1024*1024,16)==0);
        check(block_diagnostic_packed_bytes(2,1)==76);
        check(block_diagnostic_submission_allowed(0,1));
        check(block_diagnostic_submission_allowed(999,1));
        check(!block_diagnostic_submission_allowed(1000,1));
        check(!block_diagnostic_submission_allowed(1001,1));
        check(!block_diagnostic_submission_allowed(UINT64_MAX,30000));
        check(!block_diagnostic_submission_allowed(0,0));
        BlockDiagnosticLedger bounded;
        for(size_t i=0;i<BlockDiagnosticLedger::capacity;++i)bounded.complete_batch(rows.data(),1,false);
        bool full=false;try{bounded.complete_batch(rows.data(),1,false);}catch(const std::runtime_error&){full=true;}
        check(full && bounded.size()==BlockDiagnosticLedger::capacity);
        std::cout<<"block diagnostics middle overflow, replay, identity, ownership and budget passed\n";
        return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}

