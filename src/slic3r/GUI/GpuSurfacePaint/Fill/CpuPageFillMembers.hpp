#pragma once
#include "CpuPageFillLimits.hpp"
#include "CpuSparseCore.hpp"
#include <memory>

namespace Slic3r::GUI::PageFill::cpu_sparse {
// Shares immutable member blocks only, never the hover lease, graph or Source.
// Global payload ownership is counted once; each consumer admits the retained
// bytes to its own private quota, even after the producer retires its admission.
class FillMembers {
    struct IndependentScope {
        SurfacePaintHostMemoryScope* previous=surface_paint_host_memory_scope();
        IndependentScope(){surface_paint_host_memory_scope()=nullptr;}
        ~IndependentScope(){surface_paint_host_memory_scope()=previous;}
    };
    static constexpr uint64_t controls=256u;
    bool charged=false;
public:
    struct MembersOnly { PagedVector<Key>::View members; PagedVector<Selection::Ancestor>::View ancestors; } selection;
    uint64_t bytes=0;
    FillMembers()=default;
    FillMembers(const FillMembers&)=delete;
    ~FillMembers() {
        IndependentScope independent;
        selection.members={};selection.ancestors={};
        if(charged)surface_paint_host_memory().release(controls,SurfacePaintHostMemoryKind::Scratch);
    }
    template<class Check>
    static std::shared_ptr<const FillMembers> share(const Selection& source,Check&& check) {
        IndependentScope independent;
        check();
        static_assert(sizeof(FillMembers)+64u<=controls);
        auto packet=std::make_shared<FillMembers>();
        packet->bytes=source.members.retained_bytes()+source.ancestors.retained_bytes()+controls;
        detail::require(packet->bytes<=kFillHostLimitBytes,"Page shared members exceed consumer cap");
        surface_paint_host_memory().acquire(controls,SurfacePaintHostMemoryKind::Scratch);packet->charged=true;
        packet->selection.members=source.members.share();packet->selection.ancestors=source.ancestors.share();
        check();return packet;
    }
    struct Admission {
        SurfacePaintHostMemoryScope& scope;uint64_t bytes;
        Admission(SurfacePaintHostMemoryScope& scope,const FillMembers& packet):scope(scope),bytes(packet.bytes) {
            scope.check(bytes);scope.acquired(bytes);
        }
        ~Admission(){scope.released(bytes);}
        Admission(const Admission&)=delete;
    };
};
}
