#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageDirectQuery.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageContour.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuSparsePageSource.hpp"
#include <iostream>
#include <random>
#include "DirectPageSessionRegression.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageFillMembers.hpp"

using namespace Slic3r;
namespace cpu = Slic3r::GUI::PageFill::cpu_sparse;
namespace dq = cpu::direct;
void require(bool v,const char* s) { if(!v)throw std::runtime_error(s); }
struct Fixture : cpu::Source, dq::Input {
    std::array<std::vector<dq::Row>,2> trees;
    std::array<uint32_t,2> tokens{1,2};
    bool join=true, pass=true, flip=true;
    uint32_t first_edge=0, other_edge=0;
    uint32_t facets() const override { return 8461756; } // Sparse queries must not allocate by this count.
    uint32_t group_count() const override { return uint32_t(trees[0].size()+trees[1].size()); }
    uint32_t root_token(uint32_t r) override { return tokens.at(r)>64 ? tokens[r]+(r?uint32_t(trees[0].size()):0u) : tokens[r]; }
    dq::Row children(uint32_t g) override {
        uint32_t r=g>=trees[0].size()?1:0,base=r?uint32_t(trees[0].size()):0;
        auto row=trees[r].at(g-base);
        for(unsigned c=0;c<surface_paint_subdivision_child_count(cpu::detail::row_split(row));++c)
            if(row[c]>64)row[c]+=base;
        return row;
    }
    cpu::Link neighbor(uint32_t r,uint32_t e) override { return join&&e==(r?other_edge:first_edge) ? cpu::Link{1-r,uint8_t(r?first_edge:other_edge),flip}:cpu::Link{}; }
    void check() override {}
    dq::RootInfo describe(uint32_t f) override { return {tokens.at(f),uint32_t(trees[f].size())}; }
    bool cross(uint32_t a,uint32_t b) override { return a==b||pass; }
    void decode(uint32_t f,dq::Row* dest,uint32_t n,uint32_t base,const std::atomic<bool>&,dq::SharedLedger&) const override {
        require(n==trees[f].size(),"decode census");
        for(uint32_t i=0;i<n;++i){dest[i]=trees[f][i];
            for(unsigned c=0;c<surface_paint_subdivision_child_count(cpu::detail::row_split(dest[i]));++c)
                if(dest[i][c]>64)dest[i][c]+=base;
        }
    }
};
struct Angle : cpu::Predicate {
    bool pass;
    explicit Angle(bool p):pass(p){}
    bool admissible(const cpu::Key&) const override {return true;}
    bool cross(uint32_t a,uint32_t b) const override {return a==b||pass;}
};
unsigned compared=0;
void compare(Fixture& f,cpu::Key seed,uint32_t mat,unsigned workers=1) {
    ++compared;
    std::atomic<bool> cancelled{false};dq::Stats stats;
    auto result=dq::query(f,seed,mat,cancelled,stats,workers);
    dq::Stats member_stats;
    auto member_only=dq::query_members(f,seed,mat,cancelled,member_stats,workers);
    require(member_only.members==result.members,"members-only query changed exact selection");
    require(member_only.contours.empty() && member_only.boundaries.empty() &&
        member_stats.contours_ms==0 && member_stats.raw_contours==0,"click query produced display contours");
    require(member_stats.selected_members==result.members.size(),"click query lost member diagnostics");
    Angle predicate(f.pass);
    auto canonical=cpu::Key{seed[0],0,0,0}; auto token=f.root_token(seed[0]);
    const auto summary=[&](auto&& self,uint32_t t)->uint32_t {
        if(t<=64)return t;const auto row=f.children(t&dq::mask);const auto value=self(self,row[0]);
        for(unsigned c=1;c<surface_paint_subdivision_child_count(cpu::detail::row_split(row));++c)
            if(self(self,row[c])!=value)return UINT32_MAX;
        return value;
    };
    while(summary(summary,token)==UINT32_MAX) {
        const auto d=canonical[3], c=uint32_t((cpu::detail::path(seed)>>(2*d))&3u);
        const auto path=cpu::detail::path(canonical)|(uint64_t(c)<<(2*d));
        canonical={seed[0],uint32_t(path),uint32_t(path>>32),d+1};token=f.children(token&dq::mask)[c];
    }
    auto expected=cpu::select(f,canonical,mat,&predicate,nullptr,nullptr,true);
    cpu::compact_contours(expected.contours,[]{});
    if(expected.adaptive_geometry)cpu::freeze_membership(f,expected);
    const auto check_ancestors=[&](const cpu::Selection& selection) {
        require(selection.ancestors.size()==expected.ancestors.size(),"adaptive ancestor count differs");
        for(size_t i=0;i<expected.ancestors.size();++i)
            require(selection.ancestors[i].key==expected.ancestors[i].key &&
                selection.ancestors[i].split==expected.ancestors[i].split,"adaptive ancestor mapping differs");
    };
    check_ancestors(result);check_ancestors(member_only);
    // Hover reuse and click share the immutable proof after the query exits.
    auto packet=cpu::FillMembers::share(member_only,[]{});
    for(const auto& key:result.members) {
        const auto triangle=cpu::detail::triangle(key,cpu::detail::trail(f,key));
        require(cpu::frozen_member_triangle(packet->selection,key)==triangle,"click reconstructed the wrong adaptive triangle");
        if(key[3]<=12) {
            const auto x=double(triangle[0][0]+triangle[1][0]+triangle[2][0])/(3.*cpu::detail::D);
            const auto y=double(triangle[0][1]+triangle[1][1]+triangle[2][1])/(3.*cpu::detail::D);
            const auto hit=cpu::frozen_selection_member(packet->selection,key[0],{float(1-x-y),float(x),float(y)});
            require(hit && *hit==key,"shared adaptive selection missed an interior hover hit");
        }
    }
    require(result.members==expected.members,"direct/exact members differ");
    std::sort(result.contours.begin(),result.contours.end());std::sort(expected.contours.begin(),expected.contours.end());
    require(result.contours==expected.contours,"direct/exact contours differ");
    require(stats.candidate_roots<=2,"planner allocated whole model");
}
uint32_t tree(std::vector<dq::Row>& out,std::mt19937& rng,unsigned depth) {
    if(!depth || rng()%3==0)return 1+rng()%3;
    const auto i=uint32_t(out.size());out.push_back({});dq::Row row;
    for(auto& c:row)c=tree(out,rng,depth-1);
    if(row[0]<=64 && row[0]==row[1] && row[0]==row[2] && row[0]==row[3]){out.resize(i);return row[0];}
    out[i]=row;return 0x80000000u|i;
}
dq::Row adaptive_row(SurfacePaintSubdivision split,dq::Row colors) {
    Slic3r::GUI::gpu_paint_compact_pad_row(colors.data(),split);return colors;
}
uint32_t adaptive_tree(std::vector<dq::Row>& out,std::mt19937& rng,unsigned depth) {
    if(!depth || rng()%3==0)return rng()%3;
    const auto split=static_cast<SurfacePaintSubdivision>(rng()%7);
    const auto at=uint32_t(out.size());out.push_back({});dq::Row row{};
    for(unsigned c=0;c<surface_paint_subdivision_child_count(split);++c)row[c]=adaptive_tree(out,rng,depth-1);
    // Retain homogeneous physical subtrees too: folding must ignore padding.
    out[at]=adaptive_row(split,row);return dq::branch|at;
}
void adaptive_regression() {
    for(unsigned a=0;a<7;++a)for(unsigned b=0;b<7;++b)
        for(unsigned ae=0;ae<3;++ae)for(unsigned be=0;be<3;++be)for(unsigned flip=0;flip<2;++flip) {
            const auto sa=static_cast<SurfacePaintSubdivision>(a),sb=static_cast<SurfacePaintSubdivision>(b);
            Fixture f;f.tokens={dq::branch,dq::branch};f.first_edge=ae;f.other_edge=be;f.flip=flip!=0;
            const unsigned color=(a+b+ae+be+flip)%3;
            f.trees[0]={adaptive_row(sa,{color,(color+1)%3,color,(color+2)%3})};
            f.trees[1]={adaptive_row(sb,{(color+1)%3,color,(color+2)%3,color})};
            for(unsigned c=0;c<surface_paint_subdivision_child_count(sa);++c)
                compare(f,{0,c,0,1},f.trees[0][0][c]);
        }
    for(unsigned kind=1;kind<7;++kind) {
        Fixture f;const auto split=static_cast<SurfacePaintSubdivision>(kind);
        f.tokens={dq::branch,dq::branch};
        f.trees[0]={adaptive_row(split,{1,1,1,1})};
        f.trees[1]={adaptive_row(split,{1,1,1,1})};
        compare(f,{0,0,0,1},1); // Entire adaptive roots fold, including the physical seed.
        f.trees[0]={adaptive_row(split,{dq::branch|1,2,1,2}),adaptive_row(split,{1,1,1,1})};
        compare(f,{0,0,0,2},1); // Folded child retains only its required parent descriptors.
    }
    std::mt19937 rng(20261208);
    for(unsigned i=0;i<300;++i) {
        Fixture f;f.first_edge=i%3;f.other_edge=(i/3)%3;f.flip=(i/9)%2!=0;
        f.join=i%7!=0;f.pass=i%5!=0;
        for(unsigned r=0;r<2;++r)f.tokens[r]=adaptive_tree(f.trees[r],rng,5);
        auto token=f.tokens[0];uint32_t depth=0;uint64_t path=0;
        while(token>64) {
            const auto& row=f.trees[0][token&dq::mask];
            const auto c=rng()%surface_paint_subdivision_child_count(cpu::detail::row_split(row));
            path|=uint64_t(c)<<(2*depth++);token=row[c];
        }
        compare(f,{0,uint32_t(path),uint32_t(path>>32),depth},token,i%32?1:4);
    }
    // Full inherited edges must not consume interval bits while descending.
    // The opposite face stays coarse, and the leaf reaches the supported depth.
    Fixture deep;deep.tokens={dq::branch,1};
    for(unsigned depth=0;depth<31;++depth)
        deep.trees[0].push_back(adaptive_row(SurfacePaintSubdivision::Bisect0,
            {depth==30?1u:dq::branch|(depth+1),2,0,0}));
    compare(deep,{0,0,0,31},1,4);
    deep.pass=false;compare(deep,{0,0,0,31},1);
}
struct CancelDuringPlanning final : dq::Input {
    std::atomic<bool>& cancelled;
    unsigned described=0;
    explicit CancelDuringPlanning(std::atomic<bool>& c):cancelled(c){}
    dq::RootInfo describe(uint32_t) override {
        if(++described==100)cancelled=true;
        return {1,0};
    }
    cpu::Link neighbor(uint32_t facet,uint32_t edge) override {
        if(edge==0 && facet) return {facet-1,1,true};
        if(edge==1 && facet<1000000) return {facet+1,0,true};
        return {};
    }
    bool cross(uint32_t,uint32_t) override {return true;}
    void decode(uint32_t,dq::Row*,uint32_t,uint32_t,const std::atomic<bool>&,dq::SharedLedger&) const override {
        throw std::runtime_error("cancelled planning must never decode");
    }
    void check() override {}
};
void pressure_regression() {
    struct PressureInput final : Fixture {
        bool pressure=false;
        unsigned checks=0;
        void check() override {
            ++checks;
            auto stats=surface_paint_host_memory().stats();
            SurfacePaintHostMemoryBudget budget;
            budget.limit_bytes=stats.limit_bytes;
            budget.headroom_bytes=pressure ? 65536u : (1ull<<30);
            cpu::PageSource::admit_host_budget(budget,stats,Slic3r::GUI::PageFill::ContourLimits::hover_host_bytes);
        }
    } input;
    SurfacePaintHostVector<uint32_t> prior(32,17u);
    const auto before=surface_paint_host_memory().stats().used_bytes;
    {
        SurfacePaintHostMemoryScope scope(1ull<<30);
        dq::SharedLedger ledger(input);
        {dq::SharedLedger::Guard guard(ledger);ledger.check_locked(true);}
        require(scope.limit_bytes==(1ull<<30),"direct admission shrank the established hover quota");
        input.pressure=true;
        bool refused=false;
        std::thread worker([&] {
            try {
                std::vector<uint32_t,dq::ParallelAllocator<uint32_t>> rows{dq::ParallelAllocator<uint32_t>(ledger)};
                rows.resize(1u<<18);
            } catch(const std::bad_alloc&) {refused=true;}
        });
        worker.join();
        require(refused,"parallel growth ignored newly reduced memory headroom");
        require(scope.valid && scope.used_bytes==0,"pressure rejection leaked query allocations");
    }
    {
        SurfacePaintHostMemoryScope scope(1ull<<30);
        input.pressure=false;input.checks=0;
        dq::SharedLedger ledger(input);
        {dq::SharedLedger::Guard guard(ledger);ledger.check_locked(true);}
        dq::ParallelAllocator<uint32_t> allocator(ledger);
        auto* small=allocator.allocate(4);
        require(ledger.unchecked_growth==scope.used_bytes,"growth accounting omitted allocator overhead");
        allocator.deallocate(small,4);
        {dq::SharedLedger::Guard guard(ledger);ledger.check_locked(true);}
        const auto checks_before=input.checks;
        for(unsigned i=0;i<3;++i){auto* p=allocator.allocate(10240);allocator.deallocate(p,10240);}
        require(input.checks>=checks_before+2,"threshold-triggering allocation disappeared from new interval");
        {dq::SharedLedger::Guard guard(ledger);ledger.check_locked(true);}
        input.checks=0;
        // Thousands of tiny per-root outputs must not perform thousands of OS
        // observations. Every allocation still passes the production ledger.
        for(unsigned i=0;i<1000;++i){auto* p=allocator.allocate(4);allocator.deallocate(p,4);}
        require(input.checks<100,"tiny contour outputs polled system memory per allocation");
        input.pressure=true;input.checks=0;
        std::vector<uint32_t*> blocks;
        bool refused=false;
        try{for(unsigned i=0;i<256;++i)blocks.push_back(allocator.allocate(256));}
        catch(const std::bad_alloc&){refused=true;}
        const auto retained=scope.used_bytes;
        for(auto* p:blocks)allocator.deallocate(p,256);
        require(refused && retained<=128u*1024u,"cumulative small growth ignored new memory pressure");
        require(input.checks>0 && input.checks<16,"small growth admission was not bounded and coalesced");
        require(scope.valid&&scope.used_bytes==0,"small growth rejection leaked ownership");
    }
    require(prior==SurfacePaintHostVector<uint32_t>(32,17u),"pressure rejection changed prior painting");
    require(surface_paint_host_memory().stats().used_bytes==before,"pressure rejection leaked ledger ownership");
}
// A long strip with an angle barrier, an opening at either end and a material seam.
// Use the original sparse query as an independent byte-for-byte contour oracle.
void whole_face_regression()
{
    struct Strip final : Fixture {
        uint32_t n = 24000;
        uint32_t reads = 0;
        uint32_t split_count = 0, groups_per_split = 1;
        bool sharp = true, bypass = false, deny_scan = false;
        std::atomic<bool>* cancel_scan = nullptr;
        uint32_t facets() const override { return n; }
        dq::RootInfo describe(uint32_t face) override {
            ++reads;
            if (deny_scan && reads == 16000) throw std::bad_alloc();
            if (cancel_scan && reads == 16000) *cancel_scan = true;
            if (face >= n - split_count) return {dq::branch, groups_per_split};
            return {face == n - 2 ? 2u : 1u, 0u};
        }
        cpu::Link neighbor(uint32_t face, uint32_t edge) override {
            if (bypass && edge == 2 && (face == 0 || face == n - 3)) return {n - 3 - face, 2, false};
            if (edge == 0 && face > 0) return {face - 1, 1, true};
            if (edge == 1 && face + 1 < n) return {face + 1, 0, true};
            return {};
        }
        bool cross(uint32_t a, uint32_t b) override {
            if (bypass && (a == 0 || b == 0)) return true;
            return !sharp || (a < n / 2) == (b < n / 2);
        }
    } strip;
    std::atomic<bool> cancelled{false};
    dq::WholeFaceIndex index;
    const auto verify = [&](uint32_t facet, unsigned expected, bool reused) {
        const cpu::Key seed{facet,0,0,0};
        dq::Stats old_stats, stats;
        const auto reference = dq::query(strip, seed, 1, cancelled, old_stats, 1);
        strip.reads = 0;
        const auto result = dq::query(strip, seed, 1, cancelled, stats, 1,
            {&index, strip.n, strip.sharp ? 8.f : -1.f});
        require(result.members.size() == expected && result.members == reference.members,
                "whole-face component differs from exact members");
        require(result.contours == reference.contours, "whole-face contour differs from exact source edges");
        require(!reused || strip.reads < 10, "returning to a component scanned the archive again");
        require(stats.whole_faces && stats.index_reused == reused, "whole-face index invalidation or reuse");
        if (!reused) {
            // A click before the hover finishes must query the current hit independently.
            dq::WholeFaceIndex click_index;
            dq::Stats click;
            const auto clicked = dq::query_members(strip, seed, 1, cancelled, click, 1,
                std::chrono::steady_clock::time_point::max(), {&click_index, strip.n, strip.sharp ? 8.f : -1.f});
            require(click.whole_faces && !click.index_reused && clicked.members == reference.members &&
                    clicked.contours.empty(), "independent click disagrees with exact hover");
        }
    };
    const auto run = [&](uint32_t face, uint32_t material, dq::Stats& stats) {
        return dq::query(strip, {face,0,0,0}, material, cancelled, stats, 1, {&index, strip.n, 8.f});
    };
    dq::Stats tiny;
    require(run(strip.n - 1, 1, tiny).members.size() == 1 && !tiny.whole_faces && !index.bytes(),
            "tiny component built a model-sized table");
    strip.split_count = 1;
    dq::Stats mixed;
    require(run(0, 1, mixed).members.size() == 12000 && mixed.whole_faces && !mixed.groups,
            "a distant split root disabled indexing or forced unnecessary decoding");
    index.clear();
    strip.split_count = dq::WholeFaceIndex::split_limit + 1;
    dq::Stats many_splits;
    require(run(0, 1, many_splits).members.size() == 12000 && !many_splits.whole_faces && !index.bytes(),
            "excessive split count did not fall back to the seed-local query");
    strip.split_count = 1;
    strip.groups_per_split = dq::WholeFaceIndex::group_limit + 1;
    dq::Stats many_groups;
    require(run(0, 1, many_groups).members.size() == 12000 && !many_groups.whole_faces && !index.bytes(),
            "excessive group count did not fall back to the seed-local query");
    strip.split_count = 0;
    strip.reads = 0;
    strip.cancel_scan = &cancelled;
    dq::Stats interrupted;
    bool stopped = false;
    try { run(0, 1, interrupted); } catch (const dq::Cancelled&) { stopped = true; }
    require(stopped && !index.bytes(), "interrupted scan published a partial index");
    cancelled = false;
    strip.cancel_scan = nullptr;
    strip.reads = 0;
    strip.deny_scan = true;
    dq::Stats pressure;
    require(run(0, 1, pressure).members.size() == 12000 && !pressure.whole_faces && !index.bytes(),
            "index allocation failure prevented exact sparse selection");
    strip.deny_scan = false;
    require(!dq::WholeFaceIndex::fits(8461756), "oversized persistent index admitted");

    verify(0, 12000, false);
    verify(16000, 11998, true);
    verify(5000, 12000, true);
    dq::Stats mismatch;
    bool rejected = false;
    try { run(0, 2, mismatch); } catch (const std::runtime_error&) { rejected = true; }
    require(rejected, "cached query accepted a stale seed material");

    index.clear();
    strip.bypass = true;
    verify(0, 23998, false); // The angle barrier is internal when reached around the loop.
    strip.sharp = false;
    verify(0, 23998, false);
    verify(strip.n - 1, 1, true);
    cancelled = true;
    stopped = false;
    dq::Stats cached;
    try { dq::query(strip, {0,0,0,0}, 1, cancelled, cached, 1, {&index, strip.n, -1.f}); }
    catch (const dq::Cancelled&) { stopped = true; }
    require(stopped, "cached query ignored cancellation");
}

// A small patch of adaptive triangles in the middle of an otherwise uniform
// sheet. The sparse, unindexed algorithm is the independent reference.
void mixed_index_regression()
{
    struct Patch final : Fixture {
        uint32_t n = 20000, mid = n / 2;
        bool sharp = false, bypass = false, crease = false;
        uint32_t facets() const override { return n; }
        dq::RootInfo describe(uint32_t r) override {
            if (r == mid || r == mid + 1) return {dq::branch, uint32_t(trees[r - mid].size())};
            return {1, 0};
        }
        cpu::Link neighbor(uint32_t r, uint32_t e) override {
            if (e == 0 && r) return {r - 1, 1, flip};
            if (e == 1 && r + 1 < n) return {r + 1, 0, flip};
            if (bypass && e == 2 && (r == 0 || r == n - 1)) return {n - 1 - r, 2, false};
            return {};
        }
        bool cross(uint32_t a, uint32_t b) override {
            if (crease && std::min(a, b) == n / 4 - 1 && std::max(a, b) == n / 4) return false;
            return !sharp || (a < mid) == (b < mid);
        }
        void decode(uint32_t r, dq::Row* out, uint32_t count, uint32_t base,
                    const std::atomic<bool>& cancelled, dq::SharedLedger& ledger) const override {
            Fixture::decode(r - mid, out, count, base, cancelled, ledger);
        }
    } patch;
    std::atomic<bool> cancelled{false};
    dq::WholeFaceIndex index;
    const auto compare_patch = [&](cpu::Key key, uint32_t material, bool reused) {
        dq::Stats baseline, stats, click;
        const auto exact = dq::query(patch, key, material, cancelled, baseline, 1);
        dq::WholeFaceQuery option{&index, patch.n, (patch.sharp || patch.crease) ? 27.f : -1.f};
        const auto actual = dq::query(patch, key, material, cancelled, stats, 2, option);
        require(stats.whole_faces && stats.index_reused == reused, "mixed patch missed shared index");
        require(stats.indexed_splits == 2 && stats.patch_roots > 0 && stats.patch_roots <= 9,
                "exact patch escaped its one-ring neighborhood");
        require(actual.members == exact.members && actual.contours == exact.contours,
                "mixed selection or contour changed at a crease or partial seam");
        require(actual.ancestors.size() == exact.ancestors.size() &&
                actual.adaptive_geometry == exact.adaptive_geometry, "mixed ancestry mismatch");
        for (size_t i = 0; i < exact.ancestors.size(); ++i)
            require(actual.ancestors[i].key == exact.ancestors[i].key &&
                    actual.ancestors[i].split == exact.ancestors[i].split, "adaptive path changed");
        const auto clicked = dq::query_members(patch, key, material, cancelled, click, 2,
            std::chrono::steady_clock::time_point::max(), option);
        require(click.index_reused && clicked.members == exact.members && clicked.contours.empty(),
                "mixed click must preserve membership without emitting contours");
    };
    for (unsigned kind = 0; kind < 7; ++kind) {
        index.clear();
        patch.flip = kind % 2 == 0;
        patch.sharp = kind == 4;
        patch.bypass = kind == 2;
        patch.trees[0] = {adaptive_row(SurfacePaintSubdivision(kind), {1, 2, 1, 1})};
        patch.trees[1] = {adaptive_row(SurfacePaintSubdivision((kind + 1) % 7), {dq::branch | 1, 1, 2, 1}),
                          {1, 2, 1, 2}};
        compare_patch({0, 0, 0, 0}, 1, false);
        compare_patch({patch.mid, 1, 0, 1}, 2, true);
        compare_patch({patch.mid + 1, 0, 0, 2}, 1, true);
        compare_patch({patch.n - 1, 0, 0, 0}, 1, true);
    }
    // A folded physical tree must not leave seams in the uniform component.
    index.clear();
    patch.trees[0] = patch.trees[1] = {{1, 1, 1, 1}};
    compare_patch({patch.mid, 0, 0, 1}, 1, false);

    // The crease is far from either split. It becomes internal only by
    // crossing the folded pair and returning around the end of the strip.
    index.clear();
    patch.bypass = patch.crease = true;
    compare_patch({0, 0, 0, 0}, 1, false);
    compare_patch({patch.mid, 0, 0, 1}, 1, true);

    patch.crease = false;
    std::mt19937 rng(19258);
    for (unsigned trial = 0; trial < 12; ++trial) {
        index.clear();
        patch.flip = rng() % 2 != 0;
        patch.sharp = rng() % 2 != 0;
        patch.bypass = rng() % 2 != 0;
        for (auto& rows : patch.trees) {
            rows.clear();
            while (rows.empty()) adaptive_tree(rows, rng, 3);
        }
        compare_patch({0, 0, 0, 0}, 1, false);
        uint32_t token = dq::branch, depth = 0;
        while (token > 64) {
            token = patch.trees[0][token & dq::mask][0];
            ++depth;
        }
        compare_patch({patch.mid, 0, 0, depth}, token, true);
    }
}

int main() try {
    const auto initial=surface_paint_host_memory().stats().used_bytes;
    SurfacePaintHostMemoryScope scope(64ull<<20);
    {
        whole_face_regression();
        mixed_index_regression();
        adaptive_regression();
        // Adaptive rows carry subdivision metadata in their inactive slots.
        // Internal oblique contacts and the mapped source-face seam must agree
        // with the generic exact query, without an Unsupported fallback.
        Fixture adaptive;adaptive.tokens={dq::branch,dq::branch};
        adaptive.trees[0]={{1,2,0,0}};adaptive.trees[1]={{2,1,1,0}};
        Slic3r::GUI::gpu_paint_compact_pad_row(adaptive.trees[0][0].data(),SurfacePaintSubdivision::Bisect0);
        Slic3r::GUI::gpu_paint_compact_pad_row(adaptive.trees[1][0].data(),SurfacePaintSubdivision::Trisect2);
        compare(adaptive,{0,0,0,1},1);
        Fixture f;compare(f,{0,0,0,0},1); // Unlike coplanar neighbors retain their shared edge.
        f.tokens[1]=1;compare(f,{0,0,0,0},1); // Like neighbors remove it.
        f.pass=false;compare(f,{0,0,0,0},1); // Angle excludes candidate, but it is not a mesh opening.
        f.pass=true;f.tokens[0]=0x80000000u;f.trees[0]={{1,2,2,2}};
        compare(f,{0,0,0,1},1); // Fine-to-coarse positive-length seam.
        f.tokens[1]=0x80000000u;f.trees[1]={{2,1,2,2}};
        compare(f,{0,0,0,1},1); // Orientation flip.
        f.join=false;compare(f,{0,0,0,1},1); // True openings follow the existing exact semantics.
        f.join=true;f.trees[0]={{1,1,1,1}};f.trees[1]={{1,1,1,1}};
        compare(f,{0,0,0,1},1); // Physical children fold into a canonical member.
        f.trees[0]={{0x80000001u,1,2,2},{1,1,1,1}};
        compare(f,{0,0,0,2},1); // Only the homogeneous subtree folds.
        f.join=false;f.trees[0]={{1,1,2,2}};
        {std::atomic<bool> c{false};dq::Stats st;auto r=dq::query(f,{0,0,0,1},1,c,st);
         require(r.members.size()==1,"point contact connected corner children");}
        std::mt19937 rng(18726);
        for(unsigned i=0;i<150;++i){
            Fixture sample;sample.pass=i%3!=0;sample.first_edge=i%3;sample.other_edge=(i/3)%3;sample.flip=(i/9)%2!=0;
            for(unsigned r=0;r<2;++r)sample.tokens[r]=tree(sample.trees[r],rng,4);
            uint32_t t=sample.tokens[0],d=0;uint64_t path=0;
            while(t>64){uint32_t c=rng()%4;path|=uint64_t(c)<<(2*d++);t=sample.trees[0][t&0x7fffffffu][c];}
            compare(sample,{0,uint32_t(path),uint32_t(path>>32),d},t);
        }
        std::atomic<bool> cancelled{true};dq::Stats stats;bool stopped=false;
        try{(void)dq::query(f,{0,0,0,1},1,cancelled,stats,4);}catch(const dq::Cancelled&){stopped=true;}
        require(stopped,"cancelled query ran");
        cancelled=false;stopped=false;
        CancelDuringPlanning planning(cancelled);
        try{(void)dq::query(planning,{0,0,0,0},1,cancelled,stats,4);}catch(const dq::Cancelled&){stopped=true;}
        require(stopped && planning.described<1024,"cancelled planning kept scanning the source mesh");
        cancelled=false;bool refused=false;
        {SurfacePaintHostMemoryScope tiny(100);
         try{(void)dq::query(f,{0,0,0,1},1,cancelled,stats,4);}catch(const std::bad_alloc&){refused=true;}
         require(tiny.valid&&tiny.used_bytes==0,"low-budget query leaked");}
        require(refused,"query bypassed host budget");
    }
    require(scope.valid&&scope.used_bytes==0&&surface_paint_host_memory().stats().used_bytes==initial,"query leaked ownership");
    direct_session_regression::run();
    pressure_regression();
    std::cout<<"direct Page/exact members, contours and frozen ancestors: "<<compared<<" cases; cancellation, sparse 8461756-face domain, memory cleanup passed\n";
    return 0;
} catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
