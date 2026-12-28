#pragma once
#include "DirectPageArchiveQuery.hpp"
#include "CpuPageFillMembers.hpp"
#include "CpuPageFillBatch.hpp"

namespace Slic3r::GUI::PageFill {
struct ClickQueryStats {
    cpu_sparse::direct::Stats query;
    uint64_t host_peak_bytes=0, page_reads=0;
    bool exact_fallback=false;
    double elapsed_ms=0;
};
struct ClickSelection {
    std::shared_ptr<const cpu_sparse::FillMembers> members;
    cpu_sparse::Key seed{};
    uint32_t material=0;
};

inline cpu_sparse::Selection exact_click_members(cpu_sparse::Source& page,const cpu_sparse::PageHit& hit,
    const TriangleMesh& mesh,float angle)
{
    const cpu_sparse::GeometryPredicate predicate(mesh,angle,{},false);
    const auto canonical=cpu_sparse::fill_batch_detail::canonical_seed(page,hit);
    auto selected=cpu_sparse::select(page,canonical,hit.material,&predicate,
        nullptr,nullptr,true,true,16ull<<20);
    if(selected.adaptive_geometry)cpu_sparse::freeze_membership(page,selected);
    return selected;
}

// Query scratch retires before the caller admits members to the 1 GiB click adapter.
inline ClickSelection query_click_members(const PageRegionSource& source,uint32_t facet,
    const std::array<float,3>& bary,uint32_t target,float angle,const std::atomic<bool>& cancelled,
    std::chrono::steady_clock::time_point deadline,ClickQueryStats& stats)
{
    using Clock=std::chrono::steady_clock;
    const auto began=Clock::now();
    SurfacePaintHostMemoryScope scope(ContourLimits::hover_host_bytes);
    struct Controls {
        enum : uint64_t {bytes=256u*1024u};
        Controls(){surface_paint_host_memory().acquire(bytes,SurfacePaintHostMemoryKind::Scratch);}
        ~Controls(){surface_paint_host_memory().release(bytes,SurfacePaintHostMemoryKind::Scratch);}
    };
    const auto check=[&] {
        if(cancelled.load(std::memory_order_relaxed))throw cpu_sparse::direct::Cancelled();
        if(Clock::now()>=deadline)throw std::runtime_error("Page fill gesture deadline");
        PageRegionSource::check(&source);page_host_memory_checkpoint();
    };
    try {
        Controls controls;
        check();stats.query.phase="seed";
        cpu_sparse::PageHit hit;
        {
            struct Progress {const std::atomic<bool>& cancelled;} progress{cancelled};
            cpu_sparse::PageSource page(*source.owner,*source.topology,
                [](void* p){if(static_cast<Progress*>(p)->cancelled.load(std::memory_order_relaxed))
                    throw cpu_sparse::direct::Cancelled();},&progress,
                nullptr,32u,256u,true,1u,false,deadline,ContourLimits::hover_host_bytes);
            try {hit=cpu_sparse::page_hit(page,facet,bary);}
            catch(...){stats.page_reads=page.page_reads();throw;}
            stats.page_reads=page.page_reads();
        }
        check();
        cpu_sparse::Selection selected;
        if(hit.material!=target) {
            DirectPageArchiveQuery input(source,angle,{},angle>=0.f);
            try {
                // An in-flight hover may target another component. Resolve this
                // click independently and release its scratch before handoff.
                cpu_sparse::direct::WholeFaceIndex index;
                selected=cpu_sparse::direct::query_members(input,hit.key,hit.material,cancelled,
                    stats.query,std::thread::hardware_concurrency(),deadline,input.whole_faces(index));
            }
            catch(const cpu_sparse::direct::Unsupported&) {
                check();stats.exact_fallback=true;
                struct Context {const std::atomic<bool>& cancelled;} context{cancelled};
                cpu_sparse::PageSource page(*source.owner,*source.topology,
                    [](void* p){if(static_cast<Context*>(p)->cancelled.load(std::memory_order_relaxed))
                        throw cpu_sparse::direct::Cancelled();},&context,nullptr,32,256,true,1,false,deadline,
                    ContourLimits::hover_host_bytes);
                selected=exact_click_members(page,hit,*source.geometry,angle);
                stats.query.selected_members=selected.members.size();stats.page_reads+=page.page_reads();
            }
            catch(...){input.copy_decode_stats(stats.query);throw;}
            input.copy_decode_stats(stats.query);
        } else {selected.members.push_back(hit.key);cpu_sparse::append_ancestors(selected,hit.key,hit.trail);} // Preserve a valid seed proof for the no-op adapter.
        check();
        auto members=cpu_sparse::FillMembers::share(selected,check);
        stats.query.phase="complete";stats.host_peak_bytes=scope.peak_bytes;
        stats.elapsed_ms=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
        return {std::move(members),hit.key,hit.material};
    } catch(...) {
        stats.host_peak_bytes=scope.peak_bytes;
        stats.elapsed_ms=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
        throw;
    }
}
}
