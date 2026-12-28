#include "slic3r/GUI/GpuSurfacePaint/Working/AppendRebase.hpp"
#include <iostream>
#include <stdexcept>

using namespace Slic3r::GUI;
void check(bool ok) { if (!ok) throw std::runtime_error("append rebase regression failed"); }
int main()
{
    // First checkpoint copies 70 -> 64 segments, leaving GPU values unrelocated.
    auto first = gpu_paint_plan_append_rebase_relocation(0,0,0,0,70,518075,6,37602);
    check(first.valid && first.removed_segment_count == 6 && first.removed_root_count == 37602);
    // Real failure boundary: another scratch checkpoint before any dispatch.
    auto second = gpu_paint_plan_append_rebase_relocation(
        first.removed_segment_count, first.removed_root_count,64,480473,64,480473,3,20000);
    check(second.valid && second.removed_segment_count == 9 && second.removed_root_count == 57602);
    auto third = gpu_paint_plan_append_rebase_relocation(
        second.removed_segment_count,second.removed_root_count,61,460473,61,460473,60,450000);
    check(third.valid && third.removed_segment_count == 69 && third.removed_root_count == 507602);
    // Emulate the shader's single subtraction on the original copied records.
    check(69u - third.removed_segment_count == 0u);
    check(518000u - third.removed_root_count ==
          ((518000u - first.removed_root_count) - 20000u) - 450000u);
    // Relocation completed: the next checkpoint starts a fresh offset epoch.
    auto fresh = gpu_paint_plan_append_rebase_relocation(0,0,0,0,65,30000,1,200);
    check(fresh.valid && fresh.removed_segment_count == 1 && fresh.removed_root_count == 200);
    check(!gpu_paint_plan_append_rebase_relocation(6,37602,64,480473,65,480473,3,20000).valid);
    check(!gpu_paint_plan_append_rebase_relocation(6,37602,64,480473,64,480474,3,20000).valid);
    check(!gpu_paint_plan_append_rebase_relocation(UINT32_MAX,0,64,480473,64,480473,1,20).valid);
    check(!gpu_paint_plan_append_rebase_relocation(1,UINT32_MAX,64,480473,64,480473,1,20).valid);
    check(!gpu_paint_plan_append_rebase_relocation(0,0,0,0,64,480473,64,20).valid);
    std::vector<uint32_t> pending, active{10,20,30};
    gpu_paint_merge_append_rebase_head_facets(pending,active);
    check(pending == std::vector<uint32_t>({10,20,30}) && active.empty());
    active = {20,40}; // 10 and 30 became empty but still need GPU invalidation.
    gpu_paint_merge_append_rebase_head_facets(pending,active);
    check(pending == std::vector<uint32_t>({10,20,30,40}));
    active = {40,50,20};
    gpu_paint_merge_append_rebase_head_facets(pending,active);
    check(pending == std::vector<uint32_t>({10,20,30,40,50}));
    std::cout << "PASS consecutive checkpoint relocation, fresh epoch, overflow/mixed-epoch rejection, stale head preservation\n";
}
