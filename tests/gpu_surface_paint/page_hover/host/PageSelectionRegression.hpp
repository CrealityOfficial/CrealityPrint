#pragma once
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuSparseCore.hpp"
#include <iostream>
#include <stdexcept>
#include <thread>
#include <unordered_set>
namespace page_selection_regression {
using namespace Slic3r;
namespace fill = Slic3r::GUI::PageFill::cpu_sparse;
struct UniformRing final : fill::Source {
    uint32_t facets() const override { return 200000u; }
    uint32_t group_count() const override { return 0u; }
    uint32_t root_token(uint32_t) override { return 4u; }
    std::array<uint32_t,4> children(uint32_t) override { throw std::runtime_error("uniform root has no children"); }
    fill::Link neighbor(uint32_t root, uint32_t edge) override {
        if (edge == 0u) return {(root + facets() - 1u) % facets(), 2u, false};
        if (edge == 2u) return {(root + 1u) % facets(), 0u, false};
        return {};
    }
    void check() override {}
};
inline void run() {
    // A throwing copy constructor must retire all allocations from its scope.
    {
        fill::PagedVector<fill::Key> original;
        for (uint32_t i=0; i<3000u; ++i) original.push_back({i,0u,0u,0u});
        SurfacePaintHostMemoryScope small(20000u);
        bool failed=false;
        try { fill::PagedVector<fill::Key> copy(original); }
        catch(const SurfacePaintHostMemoryScopeExceeded&) { failed=true; }
        if (!failed || !small.valid || small.used_bytes)
            throw std::runtime_error("throwing member copy leaked private quota");
    }
    const auto before = surface_paint_host_memory().stats().used_bytes;
    {
        fill::PagedVector<fill::Key>::View view;
        SurfacePaintHostMemoryScope producer(1ull<<20);
        {
            fill::PagedVector<fill::Key> data;
            for(uint32_t i=0;i<3000u;++i)data.push_back({i,0u,0u,0u});
            const auto* first=&std::as_const(data)[0];
            view=data.share();
            if(&view[0]!=first)throw std::runtime_error("sharing copied payload");
            bool blocked=false;
            try { data.push_back({}); } catch(const std::logic_error&){blocked=true;}
            if(!blocked)throw std::runtime_error("shared payload was mutable");
        }
        size_t offset=0u;
        view.for_each_block([&](auto* block,size_t count){
            static_assert(std::is_const<std::remove_pointer_t<decltype(block)>>::value,"read-only blocks exposed mutable keys");
            for(size_t i=0;i<count;++i)if(block[i][0]!=offset++)
                throw std::runtime_error("block reader changed member/export order");
        });
        if(offset!=3000u)throw std::runtime_error("block reader lost the partial tail");
        if(!producer.valid||producer.used_bytes||view[2999][0]!=2999u)
            throw std::runtime_error("owner retirement corrupted shared selection");
        std::thread consumer([shared=std::move(view)]() mutable {
            SurfacePaintHostMemoryScope unrelated(1u);
            shared={};
            if(!unrelated.valid||unrelated.used_bytes)std::terminate();
        });consumer.join();
        if(surface_paint_host_memory().stats().used_bytes!=before)
            throw std::runtime_error("cross-thread shared payload leaked");
    }
    {
        fill::detail::VisitedMasks masks;
        std::unordered_set<fill::Key,fill::detail::KeyHash> expected;
        for(uint32_t i=0;i<100000u;++i) {
            const uint32_t depth=i%32u;
            const uint64_t bits=uint64_t(i)*0x9e3779b97f4a7c15ull;
            const uint64_t path=depth ? bits&((1ull<<(2u*depth))-1u) : 0u;
            fill::Key key{i%513u,uint32_t(path),uint32_t(path>>32u),depth};
            if(masks.contains(key)!=(expected.count(key)!=0)||masks.insert(key)!=expected.insert(key).second)
                throw std::runtime_error("visited mask aliases a root/depth/path");
        }
        for(const auto& key:expected)if(!masks.contains(key)||masks.insert(key))
            throw std::runtime_error("visited mask lost a member");
    }
    SurfacePaintHostMemoryScope scope(4ull << 20);
    {
        fill::Selection selection;
        for (uint32_t i = 0; i < 200000u; ++i)
            selection.members.push_back({i, 0u, 0u, 0u});
        if (selection.members.size() != 200000u || selection.members[199999][0] != 199999u)
            throw std::runtime_error("member ordering changed");
        std::sort(selection.members.begin(), selection.members.end(), [](const auto& a, const auto& b) { return a[0] > b[0]; });
        if (selection.members.front()[0] != 199999u)
            throw std::runtime_error("paged random-access ordering changed");
    }
    if (!scope.valid || scope.used_bytes || surface_paint_host_memory().stats().used_bytes != before)
        throw std::runtime_error("member storage leaked or mischarged");
    std::cout << "selection growth within 4 MiB passed, peak=" << scope.peak_bytes << '\n';
    scope.close();
    SurfacePaintHostMemoryScope query(8ull << 20);
    {
        UniformRing source;
        const auto selected = fill::select(source, {0u,0u,0u,0u}, 4u, nullptr, nullptr, nullptr, true, true);
        if (selected.members.size() != source.facets() || selected.members.back()[0] != source.facets()-1u)
            throw std::runtime_error("compact traversal lost exact connected members");
    }
    if (!query.valid || query.used_bytes) throw std::runtime_error("traversal leaked quota");
    std::cout << "connected query within 8 MiB passed, peak=" << query.peak_bytes << '\n';
    query.close();
    SurfacePaintHostMemoryScope growth(32ull<<20);
    {
        fill::PagedVector<fill::Key> accumulated;
        for(uint32_t round=0;round<16u;++round){
            for(uint32_t i=0;i<125000u;++i)accumulated.push_back({round*125000u+i,0u,0u,0u});
            if(accumulated.back()[0]!=accumulated.size()-1u)throw std::runtime_error("growing selection lost exact keys");
        }
        if(accumulated.size()!=2000000u)throw std::runtime_error("multi-round member growth truncated");
        bool refused=false;
        try{accumulated.reserve(3000000u);}catch(const SurfacePaintHostMemoryScopeExceeded&){refused=true;}
        if(!refused||accumulated.size()!=2000000u||accumulated.back()[0]!=1999999u)
            throw std::runtime_error("growth cap changed existing selection");
    }
    if(!growth.valid||growth.used_bytes||surface_paint_host_memory().stats().used_bytes!=before)
        throw std::runtime_error("bounded growth failure leaked quota");
    std::cout<<"16 growth rounds/2000000 exact members, cap rejection and cleanup passed\n";
}
}
