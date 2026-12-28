#pragma once
#include "CpuPageFillLimits.hpp"
#include "CpuSparseCore.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Operations/RegionEdit.hpp"
#include <algorithm>
#include <memory>

namespace Slic3r::GUI::PageFill::cpu_sparse {
// Region controls and the immutable member provider cross the worker boundary.
// Global payload accounting follows the last shared owner; private ownership
// belongs to the producing scope until it closes before publication.
struct ChargedFillRegion final : GpuPaintRegionEdit {
    explicit ChargedFillRegion(uint64_t bytes):charged(bytes),scope(surface_paint_host_memory_scope()) {
        surface_paint_host_memory().acquire(size_t(charged),SurfacePaintHostMemoryKind::Scratch);
    }
    ~ChargedFillRegion() {
        auto*& current=surface_paint_host_memory_scope();auto* previous=current;
        if(current!=scope)current=nullptr;
        member_source.reset();
        std::vector<GpuPaintRegionCell>().swap(cells);
        surface_paint_host_memory().release(size_t(charged),SurfacePaintHostMemoryKind::Scratch);
        current=previous;
    }
    uint64_t charged;
    SurfacePaintHostMemoryScope* scope;
};

class PagedFillCells final : public GpuPaintRegionCellSource {
public:
    struct ReverseRun { uint32_t begin,end; };
    static constexpr uint64_t controls=512u;
    PagedFillCells(PagedVector<Key>::View members,PagedVector<Key>&& owned,SurfacePaintHostVector<ReverseRun>&& runs,uint32_t target)
        : m_owned(std::move(owned)),m_members(std::move(members)),m_target(target),m_scope(surface_paint_host_memory_scope()) {
        surface_paint_host_memory().acquire(controls,SurfacePaintHostMemoryKind::Scratch);
        m_reverse=std::move(runs);
    }
    ~PagedFillCells() override {
        // The immutable provider can outlive its worker and be retired by the GUI.
        auto*& current=surface_paint_host_memory_scope();auto* previous=current;
        if(current!=m_scope)current=nullptr;
        m_owned.clear();
        SurfacePaintHostVector<ReverseRun>().swap(m_reverse);
        surface_paint_host_memory().release(controls,SurfacePaintHostMemoryKind::Scratch);
        current=previous;
    }
    size_t size()const noexcept override{return m_members.size();}
    uint64_t retained_bytes()const noexcept override {
        return m_members.retained_bytes()+controls+m_reverse.capacity()*sizeof(ReverseRun)+(m_reverse.capacity()?32u:0u);
    }
    GpuPaintRegionCell at(size_t index)const override {
        if(index>=size())throw std::out_of_range("Page fill member index");
        auto after=std::upper_bound(m_reverse.begin(),m_reverse.end(),index,
            [](size_t value,const ReverseRun& run){return value<run.begin;});
        if(after!=m_reverse.begin()) {
            const auto& run=*std::prev(after);
            if(index<run.end)index=run.end-1u-(index-run.begin);
        }
        const auto& key=m_members[index];
        return {{key[0],uint16_t(key[3]),detail::path(key)},m_target};
    }
private:
    PagedVector<Key> m_owned; // Cold results keep their originating private admission until retirement.
    PagedVector<Key>::View m_members;
    SurfacePaintHostVector<ReverseRun> m_reverse;
    uint32_t m_target;
    SurfacePaintHostMemoryScope* m_scope;
};

template<class SelectionView, class Check>
std::shared_ptr<GpuPaintRegionEdit> make_fill_region(const SelectionView& selection,
    uint32_t source_material,uint32_t target,uint32_t facets,const SurfacePaintRevision& revision,
    uint64_t retained_bytes,Check&& check,PagedVector<Key>* transfer=nullptr)
{
    constexpr uint64_t limit=kFillHostLimitBytes;
    check();
    detail::require(surface_paint_state_code_is_valid(target)&&source_material<=kSurfacePaintMaterialCount&&facets>0,
        "Page fill invalid material/geometry");
    detail::require(!selection.members.empty()&&selection.members.size()<=kGpuPaintRegionMaxSelectedCells,
        "Page fill incomplete/oversize selection");
    const size_t count=target==source_material?0u:selection.members.size();
    const uint64_t reservation=sizeof(ChargedFillRegion)+256u+(count?PagedFillCells::controls:0u);
    detail::require(retained_bytes<=limit&&reservation<=limit-retained_bytes,"Page fill joint Host cap");
    auto result=std::make_shared<ChargedFillRegion>(sizeof(ChargedFillRegion)+256u);
    result->base_revision=revision;
    if(!count){check();return result;}
    auto members=selection.members.share();
    SurfacePaintHostVector<PagedFillCells::ReverseRun> reverse;
    PagedVector<Key> normalized;
    // Hover is root-ascending/child-descending; cold multi-seed batches are
    // root-ascending/child-ascending. Adapt descending facet runs by address,
    // without sorting or copying millions of immutable keys.
    bool ordered=true;int direction=0;size_t begin=0;
    GpuPaintRegionInterval previous{};uint32_t previous_facet=UINT32_MAX;
    const auto check_bytes=[&] {
        const auto extra=normalized.retained_bytes()+reverse.capacity()*sizeof(PagedFillCells::ReverseRun)+(reverse.capacity()?32u:0u);
        detail::require(extra<=limit-retained_bytes-reservation,"Page fill order adapter cap");
    };
    for(size_t i=0;i<count;++i) {
        if((i&255u)==0u)check();
        const auto& key=members[i];
        detail::require(key[3]<=kSurfacePaintMaxLevel,"Page fill unsupported logical depth");
        const SurfacePaintCellKey logical{key[0],uint16_t(key[3]),detail::path(key)};
        detail::require(logical.facet_id<facets&&surface_paint_cell_key_is_valid(logical),"Page fill malformed logical key");
        GpuPaintRegionInterval interval;detail::require(gpu_paint_region_key_interval(logical,interval),"Page fill invalid interval");
        if(i&&previous_facet==key[0]) {
            const int next=previous.hi<interval.lo?1:interval.hi<previous.lo?-1:0;
            detail::require(next!=0,"Page fill overlapping logical cells");
            if(direction&&direction!=next)ordered=false;
            direction=next;
        }else {
            if(i&&key[0]<previous_facet)ordered=false;
            if(direction<0){reverse.push_back({uint32_t(begin),uint32_t(i)});check_bytes();}
            begin=i;direction=0;
        }
        previous_facet=key[0];previous=interval;
    }
    if(direction<0){reverse.push_back({uint32_t(begin),uint32_t(count)});check_bytes();}
    if(!ordered) {
        // Compatibility for explicitly unordered callers; the production query
        // and shared-hover paths never take this additional bounded copy.
        SurfacePaintHostVector<PagedFillCells::ReverseRun>().swap(reverse);
        for(size_t i=0;i<count;++i){if((i&255u)==0u){check();check_bytes();}normalized.push_back(members[i]);}
        check_bytes();uint64_t comparisons=0;
        std::sort(normalized.begin(),normalized.end(),[&](const Key& a,const Key& b){
            if((comparisons++&4095u)==0u)check();
            return a[0]!=b[0]?a[0]<b[0]:gpu_paint_region_morton_lo(a[1])<gpu_paint_region_morton_lo(b[1]);
        });
        members=normalized.share();
        previous_facet=UINT32_MAX;
        for(size_t i=0;i<count;++i) {
            if((i&255u)==0u)check();const auto& key=members[i];GpuPaintRegionInterval interval;
            detail::require(gpu_paint_region_key_interval({key[0],uint16_t(key[3]),detail::path(key)},interval),"Page fill invalid interval");
            detail::require(previous_facet!=key[0]||previous.hi<interval.lo,"Page fill overlapping logical cells");
            previous_facet=key[0];previous=interval;
        }
    }
    auto owned=normalized.empty()&&transfer?std::move(*transfer):std::move(normalized);
    result->member_source=std::make_shared<PagedFillCells>(std::move(members),std::move(owned),std::move(reverse),target);
    check();result->validated_source_facets=facets;return result;
}
}
