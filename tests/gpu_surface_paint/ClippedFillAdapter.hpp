#ifndef GPU_PAINT_TEST_CLIPPED_FILL_ADAPTER_HPP
#define GPU_PAINT_TEST_CLIPPED_FILL_ADAPTER_HPP
#include "libslic3r/TriangleSelector.hpp"
#include <utility>
namespace GpuPaintTest {
// One test source links both old and new production libraries. Only the newly
// added clipping argument participates in SFINAE; no substitute selection is run.
template<class Selector,class... Args>
auto clipped_region_impl(int,Selector& selector,const Slic3r::TriangleSelector::ClippingPlane& clip,
    bool& production_api,Args&&... args)
    -> decltype(selector.build_gpu_region_edit(std::forward<Args>(args)...,clip),bool())
{ production_api=true;return selector.build_gpu_region_edit(std::forward<Args>(args)...,clip); }
template<class Selector,class... Args>
bool clipped_region_impl(long,Selector& selector,const Slic3r::TriangleSelector::ClippingPlane&,
    bool& production_api,Args&&... args)
{ production_api=false;return selector.build_gpu_region_edit(std::forward<Args>(args)...); }
template<class Selector,class... Args>
bool clipped_region(Selector& selector,const Slic3r::TriangleSelector::ClippingPlane& clip,
    bool& production_api,Args&&... args)
{ return clipped_region_impl(0,selector,clip,production_api,std::forward<Args>(args)...); }
template<class Selector,class... Args>
auto clipped_cells_impl(int,Selector& selector,const Slic3r::TriangleSelector::ClippingPlane& clip,
    bool& production_api,Args&&... args)
    -> decltype(selector.build_fill_region_cells(std::forward<Args>(args)...,clip),bool())
{ production_api=true;return selector.build_fill_region_cells(std::forward<Args>(args)...,clip); }
template<class Selector,class... Args>
bool clipped_cells_impl(long,Selector& selector,const Slic3r::TriangleSelector::ClippingPlane&,
    bool& production_api,Args&&... args)
{ production_api=false;return selector.build_fill_region_cells(std::forward<Args>(args)...); }
template<class Selector,class... Args>
bool clipped_cells(Selector& selector,const Slic3r::TriangleSelector::ClippingPlane& clip,
    bool& production_api,Args&&... args)
{ return clipped_cells_impl(0,selector,clip,production_api,std::forward<Args>(args)...); }
template<class Report> auto clipped_neighbor_rejections(const Report& report,int)
    -> decltype(report.clipped_neighbor_rejections)
{ return report.clipped_neighbor_rejections; }
template<class Report> uint64_t clipped_neighbor_rejections(const Report&,long) { return 0u; }
} // namespace GpuPaintTest
#endif
