#include "../hierarchy/CompleteGroupLayout.hpp"
#include <stdexcept>
#include <cstdint>
#include <limits>
using namespace Slic3r::GUI::PageHoverTest::complete_group;
static void check(bool value) { if (!value) throw std::runtime_error("layout check failed"); }
template<class E, class F> static void fails(F f) { try { f(); } catch (const E&) { return; } throw std::runtime_error("expected exception"); }
int main() {
    const auto x = complete_group_layout({10,2,3,4,5}, 256);
    check(x.group_word_offset == 24 && x.member_word_offset == 32 && x.frontier_word_offset == 47 && x.boundary_word_offset == 67);
    check(x.total_words == 112 && x.raw_bytes == 448 && x.span_bytes == 512);
    const auto empty = complete_group_layout({0,0,0,0,0}, 256);
    check(empty.total_words == 24 && empty.raw_bytes == 96 && empty.span_bytes == 256);
    fails<std::invalid_argument>([]{ complete_group_layout({32769,0,0,0,0},4); });
    fails<std::invalid_argument>([]{ complete_group_layout({1,2,1,0,0},4); });
    fails<std::invalid_argument>([]{ complete_group_layout({1,0,1,0,0},4); });
    fails<std::invalid_argument>([]{ complete_group_layout({1,0,0,1,0},4); });
    fails<std::invalid_argument>([]{ complete_group_layout({1,1,1,1048577,0},4); });
    fails<std::invalid_argument>([]{ complete_group_layout({0,0,0,0,0},3); });

    const auto block = complete_group_layout({1,1,1,0,0},4);
    const auto a = budget_assessment(18575080,16*1024*1024+block.span_bytes,100,200,32*1024*1024);
    check(a.total_bytes == 18575080+100+200+16*1024*1024+132 && !a.fits);
    check(budget_assessment(18575080,16*1024*1024+block.span_bytes,100,200,64*1024*1024).fits);
    check(budget_assessment(18575080,16*1024*1024+block.span_bytes,100,200,128*1024*1024).fits);
    check(!budget_assessment(32*1024*1024,block.span_bytes,0,0,32*1024*1024).fits);
    fails<std::overflow_error>([&]{ budget_assessment(std::numeric_limits<uint64_t>::max(),1,0,0,32*1024*1024); });
}

