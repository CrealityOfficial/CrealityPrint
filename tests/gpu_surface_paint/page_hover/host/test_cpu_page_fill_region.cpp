#include "../hierarchy/CpuPageFillRegion.hpp"
#include <iostream>

using namespace Slic3r;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::PageHoverTest::cpu_sparse;

template<class Action> void rejects(Action action, const char* why)
{
    bool rejected = false;
    try { action(); } catch (const std::exception&) { rejected = true; }
    if (!rejected) throw std::runtime_error(why);
}

int main() try {
    const auto initial = surface_paint_host_memory().stats().used_bytes;
    {
        Selection selected;
        selected.members = {{1,0,0,0}, {0,3,0,1}, {0,0,0,1}};
        SurfacePaintRevision revision; revision.mesh_revision=7; revision.commit_revision=11;
        size_t checks=0;
        auto check=[&]{++checks;};
        auto region=make_fill_region(selected,3,4,2,revision,1024,check);
        if(region->base_revision!=revision || region->cell_count()!=3 || checks<2)
            throw std::runtime_error("complete revision-bound region transfer");
        const std::array<SurfacePaintCellKey,3> expected{{{0,1,0},{0,1,3},{1,0,0}}};
        for(size_t i=0;i<expected.size();++i)
            if(!(region->cell_at(i).key==expected[i])) throw std::runtime_error("logical address changed during transfer");
        for(size_t i=0;i<region->cell_count();++i) if(region->cell_at(i).target!=4) throw std::runtime_error("frozen target differs");
        if(surface_paint_host_memory().stats().used_bytes<=initial) throw std::runtime_error("region payload unaccounted");
        auto noop=make_fill_region(selected,3,3,2,revision,1024,check);
        if(!noop->empty()) throw std::runtime_error("same-color fill is not a no-op");
        rejects([&]{make_fill_region(selected,3,4,2,revision,kFillHostLimitBytes,check);},"joint memory cap bypass");
        rejects([&]{make_fill_region(selected,3,4,2,revision,0,[]{throw std::runtime_error("source changed");});},"stale source accepted");
        size_t calls=0;
        rejects([&]{make_fill_region(selected,3,4,2,revision,0,[&]{if(++calls==2)throw std::runtime_error("cancelled");});},"cancelled transfer accepted");
        selected.members={{0,0,0,0},{0,0,0,1}};
        rejects([&]{make_fill_region(selected,3,4,2,revision,0,check);},"overlapping ancestor accepted");
        selected.members={{0,0,0,1},{0,0,0,1}};
        rejects([&]{make_fill_region(selected,3,4,2,revision,0,check);},"duplicate accepted");
        for(const Key key: {Key{0,0,0,17},Key{0,4,0,1},Key{2,0,0,0},Key{0,0,1,1}}) {
            selected.members={key};
            rejects([&]{make_fill_region(selected,3,4,2,revision,0,check);},"malformed key accepted");
        }
        selected.members={{0,0,0,0}};
        rejects([&]{make_fill_region(selected,3,99,2,revision,0,check);},"invalid target accepted");
        const auto before=surface_paint_host_memory().stats();
        surface_paint_host_memory().set_limit(before.used_bytes);
        rejects([&]{make_fill_region(selected,3,4,2,revision,0,check);},"low-memory admission bypass");
        surface_paint_host_memory().set_limit(before.limit_bytes);
    }
    {
        // Exercise the full agreed range with real prefix-free production members.
        SurfacePaintHostMemoryScope scope(kFillHostLimitBytes);
        Selection selected;
        constexpr size_t count=50'000'000u, per_facet=1u<<20, facets=(count+per_facet-1u)/per_facet;
        for(size_t i=0;i<count;++i)
            selected.members.push_back({uint32_t(i/per_facet),
                gpu_paint_region_morton_lo(uint32_t(i%per_facet)<<12u),0u,10u});
        auto region=make_fill_region(selected,4u,3u,facets,{},scope.used_bytes,[]{});
        if(!region || !scope.valid || scope.peak_bytes>(800ull<<20) || region->cell_count()!=count || !region->cells.empty())
            throw std::runtime_error("fifty-million selection did not fit compact click preparation");
        size_t consumed=0,batches=0,peak_staging=0;
        if(!gpu_paint_visit_region_segments(*region,facets,[&](auto&& span) {
            ++batches;peak_staging=std::max(peak_staging,span.roots.capacity()*sizeof(span.roots[0]));
            const uint32_t length=span.roots.empty()?0u:gpu_paint_region_span_count(span.roots.front());
            if(length!=span.roots.size() || length==0u)
                throw std::runtime_error("bounded span grammar differs");
            for(const auto& root:span.roots) {
                const auto expected=region->cell_at(consumed++);
                if(root.facet_id!=expected.key.facet_id || root.bz!=int32_t(expected.target) ||
                    (uint64_t(root.ax)|(uint64_t(root.ay)<<16u)|(uint64_t(root.az)<<32u)|(uint64_t(root.bx)<<48u))!=expected.key.child_path)
                    throw std::runtime_error("bounded conversion changed exact keys/target");
            }
            return true;
        }) || consumed!=count || peak_staging>4096u*sizeof(GpuPaintSparseFixedPointRootGpuRecord))
            throw std::runtime_error("large selection was not consumed in bounded spans");
        static_assert(kGpuPaintPersistentHierarchyWorkingMaxRoots==4'000'000u);
        size_t windows=0, window_cells=0, max_window=0;
        while(window_cells<count) {
            auto window=gpu_paint_region_execution_window(region,window_cells);
            if(!window || window->base_revision!=region->base_revision || !window->cells.empty() ||
                window->cell_count()>kGpuPaintRegionWindowCells) throw std::runtime_error("unbounded execution window");
            uint64_t digest=1469598103934665603ull;
            for(size_t i=0;i<window->cell_count();++i) {
                const auto cell=window->cell_at(i), expected=region->cell_at(window_cells+i);
                if(!(cell.key==expected.key)||cell.target!=expected.target)throw std::runtime_error("window skipped or repeated members");
                gpu_paint_region_hash_cell(digest,cell);
            }
            if(gpu_paint_region_content_hash(*window)!=digest)throw std::runtime_error("window cached digest differs from exact input");
            size_t spans=0;
            if(!gpu_paint_visit_region_segments(*window,facets,[&](auto&&){++spans;return true;}) ||
                spans>kGpuPaintRegionWindowSpans)throw std::runtime_error("window descriptor bound exceeded");
            max_window=std::max(max_window,window->cell_count());window_cells+=window->cell_count();++windows;
        }
        if(windows<2u || gpu_paint_region_execution_window(region,count))throw std::runtime_error("window boundary failure");
        std::cout<<"execution_windows="<<windows<<" max_window_cells="<<max_window<<'\n';
        size_t cancelled_batches=0;
        if(gpu_paint_visit_region_segments(*region,facets,[&](auto&&){return ++cancelled_batches<2u;}) || cancelled_batches!=2u)
            throw std::runtime_error("span consumer cancellation ignored");
        std::cout<<"large_members="<<count<<" preparation_peak="<<scope.peak_bytes
            <<" staging_peak="<<peak_staging<<" batches="<<batches<<'\n';
        region.reset(); // Drop immutable consumers before extending the producer.
        selected.members.push_back({9u,gpu_paint_region_morton_lo(uint32_t(count%per_facet)<<12u),0u,10u});
        rejects([&]{make_fill_region(selected,4u,3u,facets,{},scope.used_bytes,[]{});},"selection cap bypass");
    }
    {
        Selection selected;
        selected.members={{0,3,0,1},{0,1,0,1},{0,0,0,1},{1,2,0,1},{1,0,0,1}};
        auto region=make_fill_region(selected,4u,2u,2u,{},selected.members.retained_bytes(),[]{});
        const std::array<uint64_t,5> expected{0,1,3,0,2};
        for(size_t i=0;i<expected.size();++i)
            if(region->cell_at(i).key.child_path!=expected[i])throw std::runtime_error("descending facet order was not adapted exactly");
        selected.members.clear();
        SurfacePaintHostMemoryScope unrelated(1024u);
        region.reset();
        if(!unrelated.valid || unrelated.used_bytes)throw std::runtime_error("foreign provider retirement mischarged the caller scope");
    }
    {
        // Many distinct facets exercise the descriptor bound independently of cells.
        Selection selected;
        for(uint32_t i=0;i<3000u;++i)selected.members.push_back({i,0u,0u,0u});
        auto region=make_fill_region(selected,1u,2u,3000u,{},selected.members.retained_bytes(),[]{});
        auto first=gpu_paint_region_execution_window(region,0u);
        if(!first || first->cell_count()!=kGpuPaintRegionWindowSpans)throw std::runtime_error("facet descriptor limit ignored");
        const auto expected=first->cell_at(1023u);
        selected.members.clear(); region.reset();
        if(!(first->cell_at(1023u).key==expected.key))throw std::runtime_error("window did not retain immutable ownership");
        {
            SurfacePaintHostMemoryScope unrelated(1024u);
            first.reset();
            if(!unrelated.valid || unrelated.used_bytes)throw std::runtime_error("foreign window retirement mischarged caller");
        }
        auto raw=std::make_shared<GpuPaintRegionEdit>();raw->cells={{{0,0,0},2u}};
        if(gpu_paint_region_execution_window(raw,0u))throw std::runtime_error("unvalidated input window accepted");
    }
    if(surface_paint_host_memory().stats().used_bytes!=initial) throw std::runtime_error("transfer leaked Host charges");
    std::cout<<"Page fill region: exact keys, frozen target/revision, no-op, malformed/overlap rejection, cancellation and memory ownership passed\n";
    return 0;
} catch(const std::exception& error) {std::cerr<<error.what()<<'\n';return 1;}
