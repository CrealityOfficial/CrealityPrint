#pragma once
// Included after BrushPageFillReplay.hpp in the native production replay TU.
#include "page_hover/hierarchy/CpuSparsePageSource.hpp"
#include "page_hover/hierarchy/CpuPagePredicate.hpp"
#include "page_hover/hierarchy/CpuPageFillRegion.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PageParentReuse.hpp"
#include "page_hover/PageParentReuse.hpp"
#include "GranularPageReaderReplay.hpp"
#include "CpuPageContourAdmissionReplay.hpp"
#include "CpuPageLargeOracleReplay.hpp"
#include "CpuPageReferenceExportReplay.hpp"
#include <numeric>
namespace {
namespace sparse_page = Slic3r::GUI::PageHoverTest::cpu_sparse;
using SparsePoint = std::array<int64_t, 3>;
using SparseSegment = std::array<SparsePoint, 2>;
using SparseLine = std::array<int64_t, 6>;
SparsePoint sparse_point(const Vec3d& value)
{
    SparsePoint result{};
    for (size_t i = 0; i < 3; ++i) {
        const double scaled = value[int(i)] * double(uint64_t{1} << 20);
        require(std::isfinite(scaled) && std::abs(scaled - std::round(scaled)) < .01,
            "Page oracle geometry must remain exactly dyadic at fixture precision");
        result[i] = int64_t(std::llround(scaled));
    }
    return result;
}
// Normalize collinear segmentation, but never erase duplicate/overlap evidence.
std::vector<SparseSegment> sparse_normalized_edges(const std::vector<SparseSegment>& input)
{
    std::map<SparseLine, std::vector<SparseSegment>> lines;
    for (auto segment : input) {
        if (segment[1] < segment[0]) std::swap(segment[0], segment[1]);
        SparsePoint direction{};
        int64_t divisor = 0;
        for (size_t i = 0; i < 3; ++i) {
            direction[i] = segment[1][i] - segment[0][i];
            divisor = std::gcd(divisor, std::abs(direction[i]));
        }
        require(divisor > 0, "Page contour contains a zero-length edge");
        for (auto& component : direction) component /= divisor;
        const auto& a = segment[0];
        lines[{direction[0], direction[1], direction[2],
            a[1]*direction[2]-a[2]*direction[1], a[2]*direction[0]-a[0]*direction[2],
            a[0]*direction[1]-a[1]*direction[0]}].push_back(segment);
    }
    std::vector<SparseSegment> result;
    for (auto& entry : lines) {
        auto& segments = entry.second;
        std::sort(segments.begin(), segments.end());
        for (size_t i = 0; i < segments.size(); ++i) {
            auto merged = segments[i];
            while (i + 1 < segments.size() && segments[i+1][0] <= merged[1]) {
                require(segments[i+1][0] == merged[1], "duplicate/overlapping Page contour evidence");
                merged[1] = segments[++i][1];
            }
            result.push_back(merged);
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}
Vec3d sparse_world(const TriangleMesh& mesh, uint32_t root, sparse_page::detail::Point point)
{
    const auto& face = mesh.its.indices.at(root);
    const double x = double(point[0])/double(sparse_page::detail::D);
    const double y = double(point[1])/double(sparse_page::detail::D);
    return mesh.its.vertices[face[0]].cast<double>()*(1.-x-y) +
        mesh.its.vertices[face[1]].cast<double>()*x + mesh.its.vertices[face[2]].cast<double>()*y;
}
struct SparsePageOracle : ConnectedFillProbe {
    void compare(const sparse_page::Selection& candidate, const sparse_page::Key& seed, float angle=-1.f,
        const TriangleSelector::ClippingPlane& clipping=TriangleSelector::ClippingPlane{})
    {
        const auto t = sparse_page::detail::triangle(seed);
        const Vec3d hit = (sparse_world(m_mesh, seed[0], t[0]) + sparse_world(m_mesh, seed[0], t[1]) +
            sparse_world(m_mesh, seed[0], t[2])) / 3.;
        TriangleSelector::bucket_fill_select_triangles(hit.cast<float>(), int(seed[0]), clipping, angle, true, true);
        FillRegionGraph selected;
        selected.revision = fill_region_revision(); selected.topology_revision = fill_region_topology_revision();
        for (size_t i = 0; i < m_triangles.size(); ++i)
            if (m_triangles[i].valid() && !m_triangles[i].is_split() && m_triangles[i].is_selected_by_seed_fill())
                selected.facets.push_back(int(i));
        std::vector<SurfacePaintCellKey> keys;
        require(fill_region_cell_keys(selected, uint64_t(16) << 20, keys), "production bucket oracle complete keys");
        std::vector<sparse_page::Key> expected, actual(candidate.members.begin(), candidate.members.end());
        for (const auto& key : keys) expected.push_back({key.facet_id, uint32_t(key.child_path),
            uint32_t(key.child_path >> 32), key.level});
        std::sort(expected.begin(), expected.end()); std::sort(actual.begin(), actual.end());
        require(actual == expected && !actual.empty(), "current Page complete membership differs from production bucket oracle");
        std::vector<SparseSegment> expected_edges, actual_edges;
        for (const auto& edge : get_seed_fill_contour()) expected_edges.push_back({
            sparse_point(m_vertices[edge[0]].v.cast<double>()), sparse_point(m_vertices[edge[1]].v.cast<double>())});
        for (const auto& edge : candidate.boundaries) {
            const auto triangle = sparse_page::detail::triangle({edge[0],edge[1],edge[2],edge[3]});
            const auto a = triangle[edge[4]], b = triangle[(edge[4]+1)%3];
            auto endpoint = [&](uint32_t parameter) {
                sparse_page::detail::Point p{};
                for (size_t k = 0; k < 2; ++k) p[k] = a[k] + (b[k]-a[k])*int64_t(parameter)/sparse_page::detail::D;
                return sparse_point(sparse_world(m_mesh, edge[0], p));
            };
            actual_edges.push_back({endpoint(edge[5]),endpoint(edge[6])});
        }
        require(sparse_normalized_edges(actual_edges) == sparse_normalized_edges(expected_edges),
            "current Page complete normalized boundaries differ from production contour oracle");
    }
    using CompatibleLeaf=std::pair<sparse_page::Key,std::array<Vec3f,3>>;
    SurfacePaintHostVector<CompatibleLeaf> compatible_partition() const {
        FillRegionGraph graph;graph.revision=fill_region_revision();graph.topology_revision=fill_region_topology_revision();
        for(size_t i=0;i<m_triangles.size();++i)
            if(m_triangles[i].valid()&&!m_triangles[i].is_split())graph.facets.push_back(int(i));
        std::vector<SurfacePaintCellKey> keys;
        require(fill_region_cell_keys(graph,uint64_t(16)<<20,keys)&&keys.size()==graph.facets.size(),
            "production compatibility leaf partition must be full-red logical keys");
        SurfacePaintHostVector<CompatibleLeaf> result;result.reserve(keys.size());
        for(size_t i=0;i<keys.size();++i) {
            const auto& key=keys[i];const auto& triangle=m_triangles[size_t(graph.facets[i])];
            result.push_back({{key.facet_id,uint32_t(key.child_path),uint32_t(key.child_path>>32),key.level},
                {m_vertices[triangle.verts_idxs[0]].v,m_vertices[triangle.verts_idxs[1]].v,m_vertices[triangle.verts_idxs[2]].v}});
        }
        return result;
    }
    bool compatibility_clipped(const sparse_page::Key& key,const TriangleSelector::ClippingPlane& clipping) const {
        FillRegionGraph graph;graph.revision=fill_region_revision();graph.topology_revision=fill_region_topology_revision();
        for(size_t i=0;i<m_triangles.size();++i)
            if(m_triangles[i].valid()&&!m_triangles[i].is_split())graph.facets.push_back(int(i));
        std::vector<SurfacePaintCellKey> keys;
        require(fill_region_cell_keys(graph,uint64_t(16)<<20,keys),"production clipping leaf keys");
        for(size_t i=0;i<keys.size();++i) {
            const auto& value=keys[i];
            if(sparse_page::Key{value.facet_id,uint32_t(value.child_path),uint32_t(value.child_path>>32),value.level}==key) {
                for(int vertex:m_triangles[size_t(graph.facets[i])].verts_idxs)
                    if(clipping.is_active()&&clipping.is_mesh_point_clipped(m_vertices[size_t(vertex)].v))return true;
                return false;
            }
        }
        throw std::runtime_error("production clipping key absent from compatible partition");
    }
    const TriangleMesh& m_mesh;
    SparsePageOracle(const TriangleMesh& mesh, const std::vector<ColorRGBA>& palette)
        : ConnectedFillProbe(mesh,palette), m_mesh(mesh) {}
};
#include "CpuPagePredicateReplay.hpp"
sparse_page::Key sparse_first_seed(sparse_page::PageSource& source, uint32_t material, uint32_t preferred_root)
{
    using SummaryMap = std::unordered_map<uint32_t,uint32_t,std::hash<uint32_t>,std::equal_to<uint32_t>,
        sparse_page::detail::Allocator<std::pair<const uint32_t,uint32_t>>>;
    SummaryMap states;
    auto summary = [&](auto&& self, uint32_t token, uint32_t depth) -> uint32_t {
        source.check(); require(depth <= 31, "Page seed depth");
        if (token <= 64u) return token;
        const auto group = token & 0x7fffffffu;
        const auto entry = states.try_emplace(group, 65u);
        if (!entry.second) { require(entry.first->second != 65u, "Page seed cycle"); return entry.first->second; }
        const auto children = source.children(group);
        uint32_t state = self(self,children[0],depth+1);
        for (size_t i = 1; i < 4; ++i) if (self(self,children[i],depth+1) != state) state = UINT32_MAX;
        states[group] = state; return state;
    };
    auto find = [&](auto&& self, uint32_t token, sparse_page::Key key, sparse_page::Key& found) -> bool {
        const auto state = summary(summary,token,key[3]);
        if (state == material) { found = key; return true; }
        if (state != UINT32_MAX) return false;
        const auto children = source.children(token & 0x7fffffffu);
        for (uint32_t child = 0; child < 4; ++child) {
            const auto path = sparse_page::detail::path(key) | (uint64_t(child) << (2*key[3]));
            if (self(self,children[child],{key[0],uint32_t(path),uint32_t(path>>32),key[3]+1},found)) return true;
        }
        return false;
    };
    sparse_page::Key found{};
    require(find(find,source.root_token(preferred_root),{preferred_root,0,0,0},found), "Page fixture requested material seed exists");
    return found;
}
void sparse_page_query(BrushPageFillFixture& fixture, const char* phase, uint32_t material,
    uint32_t root, nlohmann::json& rows)
{
    const auto before = fixture.owner->current_page_baseline();
    const auto history = fixture.owner->history_cursor();
    const auto began = std::chrono::steady_clock::now();
    sparse_page::Selection result;
    sparse_page::Key seed{};
    nlohmann::json row;
    GpuPaintArchiveReadCursor::Stats stats;
    uint64_t page_reads=0; uint32_t groups=0;
    uint64_t peak = 0;
    {
        SurfacePaintHostMemoryScope scope(uint64_t(128) << 20);
        {
            sparse_page::PageSource source(*fixture.owner, fixture.topology);
            seed = sparse_first_seed(source,material,root);
            result = sparse_page::select(source,seed,material);
            source.check();
            stats=source.stats();page_reads=source.page_reads();groups=source.group_count();
        }
        peak = scope.peak_bytes;
        require(scope.valid, "Page candidate private ownership scope became invalid");
        scope.close(); // Result survives; never release an older owner inside this quota.
    }
    const double elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-began).count();
    row={{"name",phase},{"passed",false},{"endpoint","cpu_exact_selection"},
        {"source","current committed immutable working Page archive"},{"page_reads",page_reads},
        {"registered_groups",groups},{"cursor_cache_hits",stats.cached_pages},
        {"cursor_materialized_pages",stats.materialized_pages},{"cursor_encoded_blocks",stats.encoded_blocks},
        {"cursor_cold_blocks",stats.cold_blocks},{"cursor_cold_read_bytes",stats.cold_read_bytes},
        {"cursor_cache_misses",stats.cache_misses},{"cursor_cache_evictions",stats.cache_evictions},
        {"cursor_cache_peak_bytes",stats.cache_peak_bytes},{"cursor_cache_blocks",8},
        {"source_provenance",before.receipt ? uint32_t(before.receipt->provenance()) : 0u},
        {"commit_revision",before.revision.commit_revision},{"archive_revision",before.archive->revision}};
    row["cpu_selection_ms"]=elapsed;
    row["host_peak_bytes"] = peak; row["member_count"] = result.members.size(); row["boundary_count"] = result.boundaries.size();
    require(fixture.owner->current_page_baseline().receipt == before.receipt && fixture.owner->history_cursor() == history,
        "Page query changed authority or history");
    const auto profile_began=std::chrono::steady_clock::now();
    sparse_page::PageSource::Costs costs;
    sparse_page::Selection profiled;
    {
        SurfacePaintHostMemoryScope scope(sparse_page::PageSource::host_limit_bytes);
        {
            sparse_page::PageSource source(*fixture.owner,fixture.topology,nullptr,nullptr,&costs);
            profiled=sparse_page::select(source,seed,material);
            source.check();
            require(costs.check_calls>0 && costs.authority_calls==costs.check_calls &&
                costs.memory_calls>0 && costs.root_calls>0 && costs.node_calls>0 &&
                costs.page_calls==source.page_reads() && costs.authority_ns>0 && costs.root_ns>0,
                "actual Page optional profile counters missing");
        }
        scope.close();
    }
    require(profiled.members==result.members && profiled.boundaries==result.boundaries &&
        profiled.contours==result.contours && profiled.operation_count==result.operation_count,
        "actual Page profiling changed exact output");
    const double profile_elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-profile_began).count();
    // Fresh sources isolate cache capacity from authority batching.
    for (const auto option : {std::array<uint32_t,4>{32u,1u,0u,0u}, {48u,1u,0u,0u}, {48u,256u,0u,0u},
        {32u,1u,1u,0u}, {32u,256u,1u,0u}, {32u,256u,1u,4096u}, {32u,256u,1u,64u}, {32u,256u,1u,1u}}) {
        sparse_page::Selection candidate;
        sparse_page::PageSource::Costs option_costs;
        {
            SurfacePaintHostMemoryScope scope(sparse_page::PageSource::host_limit_bytes);
            {
                sparse_page::PageSource source(*fixture.owner,fixture.topology,nullptr,nullptr,&option_costs,option[0],option[1],option[2]!=0u,option[3]);
                candidate=sparse_page::select(source,seed,material); source.check();
                require(source.cache_blocks()==option[0] && source.validation_batch()==option[1] && source.encoding_pages()==option[3],
                    "Page experiment silently changed requested options");
                require(source.stats().cache_peak_bytes<=sparse_page::PageSource::source_cache_limit_bytes,
                    "Page experiment exceeded content budget");
                if(option[1]>1u) require(option_costs.authority_calls<option_costs.check_calls,
                    "Page batched authority checks were not coalesced");
            }
            require(scope.valid,"Page experiment ownership scope"); scope.close();
        }
        require(candidate.members==result.members && candidate.boundaries==result.boundaries &&
            candidate.contours==result.contours && candidate.operation_count==result.operation_count,
            "Page cache/batch experiment changed complete output");
    }
    row["profile_output_equal"]=true;
    row["profile_cpu_selection_ms"]=profile_elapsed;
    row["profile_check_calls"]=costs.check_calls;row["profile_check_ns"]=costs.check_ns;
    row["profile_authority_calls"]=costs.authority_calls;row["profile_authority_ns"]=costs.authority_ns;
    row["profile_page_calls"]=costs.page_calls;row["profile_page_ns"]=costs.page_ns;
    row["profile_memory_calls"]=costs.memory_calls;row["profile_memory_ns"]=costs.memory_ns;
    // Timers must retire during stack unwinding, including cancellation.
    {
        bool cancelled=false;
        auto cancel=[](void* context){if(*static_cast<bool*>(context))throw std::runtime_error("profile cancellation");};
        sparse_page::PageSource::Costs interrupted;
        sparse_page::PageSource source(*fixture.owner,fixture.topology,cancel,&cancelled,&interrupted);
        const auto calls=interrupted.check_calls; cancelled=true;
        bool rejected=false;
        try {source.check();} catch(const std::runtime_error&) {rejected=true;}
        require(rejected && interrupted.check_calls==calls+1 && interrupted.check_ns>0,
            "Page optional profile lost throwing check cost");
    }
    // Independent production projection is deliberately AFTER the cold candidate endpoint.
    SparsePageOracle oracle(fixture.mesh,fixture.palette);
    oracle.deserialize(fixture.exact_selector_data(),true); oracle.compare(result,seed);
    row["oracle_complete_members_equal"] = true; row["oracle_normalized_boundaries_equal"] = true;
    row["passed"]=true;rows.push_back(std::move(row));
}
void sparse_page_navigate(BrushPageFillFixture& fixture, GpuPaintCanonicalStoreHistoryDirection direction)
{
    GpuPaintCanonicalStoreHistoryPreflight preflight; GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport report;
    require(fixture.owner->prepare_page_history_transition(direction,preflight,target,report) ==
        GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && fixture.owner->commit_history_transition(preflight,report) ==
        GpuPaintCanonicalStoreShadowStatus::HistorySwitched, "Page sparse real history transition");
    fixture.source = stage_current_page(fixture.owner,fixture.work,fixture.publish,fixture.options);
}
template<class Action> void sparse_expect_rejected(Action&& action, const char* reason)
{
    bool rejected = false;
    try { action(); } catch (const std::runtime_error&) { rejected = true; }
    require(rejected,reason);
}
// Shared verbatim by the lightweight standalone CPU regression harness.
void sparse_page_batch_faults(BrushPageFillFixture& fixture,bool memo=false,uint32_t encoding=0u)
{
    const uint32_t cache=memo?32u:48u;
    sparse_expect_rejected([&]{sparse_page::PageSource source(*fixture.owner,fixture.topology,nullptr,nullptr,nullptr,48u,256u,true);},
        "Page memo exceeded combined source-content budget");
    for (const auto slots : {0u,64u})
        sparse_expect_rejected([&]{sparse_page::PageSource source(*fixture.owner,fixture.topology,nullptr,nullptr,nullptr,slots,1u,memo);},
            "Page accepted cache capacity outside the experimental budget");
    for (const auto batch : {0u,4096u})
        sparse_expect_rejected([&]{sparse_page::PageSource source(*fixture.owner,fixture.topology,nullptr,nullptr,nullptr,cache,batch,memo);},
            "Page accepted unsupported validation cadence");
    for(const auto width : {2u,128u,4095u})
        sparse_expect_rejected([&]{sparse_page::PageSource source(*fixture.owner,fixture.topology,nullptr,nullptr,nullptr,32u,256u,true,width);},
            "Page accepted unsupported encoding granularity");
    bool cancelled=false;
    auto cancel=[](void* context){if(*static_cast<bool*>(context))throw std::runtime_error("batched Page cancellation");};
    {
        sparse_page::PageSource source(*fixture.owner,fixture.topology,cancel,&cancelled,nullptr,cache,256u,memo,encoding);
        source.check(); const auto checks=source.authority_checks();
        for(uint32_t i=0;i<256u;++i)source.step();
        require(source.authority_checks()>checks,"Page authority operation bound not enforced");
        source.check(); const auto timed=source.authority_checks();
        std::this_thread::sleep_for(std::chrono::milliseconds(11));source.step();
        require(source.authority_checks()>timed,"Page authority time bound not enforced");
        source.check();cancelled=true;
        sparse_expect_rejected([&]{source.step();},"Page cancellation skipped between authority checkpoints");
        cancelled=false;
    }
    {
        struct Pressure {SurfacePaintHostMemoryScope* scope;uint32_t calls=0;bool armed=false,fired=false;};
        SurfacePaintHostMemoryScope scope(sparse_page::PageSource::host_limit_bytes);
        Pressure pressure{&scope};
        auto exhaust=[](void* context){auto& state=*static_cast<Pressure*>(context);
            if(state.armed && ++state.calls==30u){state.fired=true;state.scope->limit_bytes=state.scope->used_bytes;}};
        bool refused=false;
        {
            sparse_page::PageSource source(*fixture.owner,fixture.topology,exhaust,&pressure,nullptr,cache,256u,memo,encoding);
            const auto seed=sparse_first_seed(source,3u,0u);pressure.armed=true;
            try{(void)sparse_page::select(source,seed,3u);}catch(const std::bad_alloc&){refused=true;}
        }
        require(pressure.fired && refused && scope.valid,"Page batch bypassed in-flight Host quota refusal");
    }
    // Force the final boundary to observe a real epoch ABA or cancellation.
    struct FinalGuard final : sparse_page::Source {
        sparse_page::PageSource& inner;BrushPageFillFixture& fixture;bool& cancelled;bool change;uint32_t forced=0;
        FinalGuard(sparse_page::PageSource& source,BrushPageFillFixture& value,bool& flag,bool mutation)
            :inner(source),fixture(value),cancelled(flag),change(mutation){}
        uint32_t facets()const override{return inner.facets();}
        uint32_t group_count()const override{return inner.group_count();}
        uint32_t root_token(uint32_t root)override{return inner.root_token(root);}
        std::array<uint32_t,4> children(uint32_t group)override{return inner.children(group);}
        sparse_page::Link neighbor(uint32_t root,uint32_t edge)override{return inner.neighbor(root,edge);}
        void step()override{inner.step();}
        void check()override{
            if(++forced==2u){
                if(change){sparse_page_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Undo);
                    sparse_page_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Redo);}
                else cancelled=true;
            }
            inner.check();
        }
    };
    for(const bool mutate : {true,false}) {
        const auto before=fixture.owner->current_page_baseline();
        sparse_page::PageSource source(*fixture.owner,fixture.topology,cancel,&cancelled,nullptr,cache,256u,memo,encoding);
        const auto seed=sparse_first_seed(source,3u,0u);
        FinalGuard guard(source,fixture,cancelled,mutate);
        sparse_expect_rejected([&]{(void)sparse_page::select(guard,seed,3u);},
            "Page final forced check exposed a stale or cancelled selection");
        require(guard.forced==2u && fixture.owner->current_page_baseline().receipt==before.receipt,
            "Page final forced guard did not exercise equal-receipt epoch ABA/cancellation");
        cancelled=false;
    }
    {
        sparse_page::PageSource source(*fixture.owner,fixture.topology,nullptr,nullptr,nullptr,cache,256u,memo,encoding);
        source.check();
        const auto before=fixture.owner->current_page_baseline();
        sparse_page_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Undo);
        sparse_page_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Redo);
        require(fixture.owner->current_page_baseline().receipt==before.receipt,"batched ABA receipt not restored");
        sparse_expect_rejected([&]{for(uint32_t i=0;i<256u;++i)source.step();},
            "Page batched checkpoint missed Undo/Redo epoch ABA");
    }
}
void sparse_page_production_host_policy()
{
    constexpr uint64_t gib=uint64_t(1)<<30;
    constexpr uint64_t allowance=uint64_t(128)<<10;
    const SurfacePaintHostMemoryTelemetry telemetry{8*gib,2*gib,true};
    SurfacePaintHostMemoryStats stats;
    stats.limit_bytes=UINT64_MAX;
    auto reject=[&](uint64_t owned,const char* reason) {
        stats.used_bytes=owned;
        const auto policy=surface_paint_select_host_memory_budget(telemetry,owned);
        require(policy.headroom_bytes>allowance,"policy regression requires positive OS headroom");
        SurfacePaintHostMemoryScope scope(sparse_page::PageSource::host_limit_bytes);
        sparse_expect_rejected([&]{sparse_page::PageSource::admit_host_budget(policy,stats);},reason);
        require(scope.valid && scope.used_bytes==0,"denied policy request allocated candidate Host payload");
    };
    reject(4*gib,"positive OS headroom admitted an exhausted production Host cap");
    reject(4*gib+1,"positive OS headroom admitted a policy cap below current Host ownership");
    for(bool ledger_is_smaller:{false,true}) {
        stats.used_bytes=4*gib-allowance;
        stats.limit_bytes=ledger_is_smaller?stats.used_bytes+allowance/2:UINT64_MAX;
        const auto policy=surface_paint_select_host_memory_budget(telemetry,stats.used_bytes);
        const uint64_t expected=ledger_is_smaller?allowance/2:allowance;
        const uint64_t before=surface_paint_host_memory().stats().used_bytes;
        {
            SurfacePaintHostMemoryScope scope(sparse_page::PageSource::host_limit_bytes);
            {
                SurfacePaintHostVector<uint8_t> existing(1024u);
                const auto prior=scope.used_bytes;
                sparse_page::PageSource::admit_host_budget(policy,stats);
                require(scope.limit_bytes==prior+expected,"production/ledger remaining allowance did not constrain private quota");
                SurfacePaintHostVector<uint8_t> admitted(size_t(expected-32u));
                bool refused=false;
                try {SurfacePaintHostVector<uint8_t> extra(1u);}
                catch(const SurfacePaintHostMemoryScopeExceeded&){refused=true;}
                require(refused && scope.used_bytes==scope.limit_bytes,
                    "real Host allocator admitted payload above the remaining production allowance");
            }
            require(scope.valid && scope.used_bytes==0,"policy quota allocation ownership did not retire cleanly");
        }
        require(surface_paint_host_memory().stats().used_bytes==before,"policy regression changed production Host ownership");
    }
    stats.used_bytes=0;stats.limit_bytes=UINT64_MAX;
    for (bool hover : {false,true}) {
        SurfacePaintHostMemoryScope scope(512ull<<20);
        const auto policy=surface_paint_select_host_memory_budget(telemetry,0);
        if (hover) sparse_page::PageSource::admit_host_budget(policy,stats,512ull<<20);
        else sparse_page::PageSource::admit_host_budget(policy,stats);
        require(scope.limit_bytes==(hover?512ull:128ull)<<20,
            "hover override changed the default click budget or retained the old hover clamp");
        stats.limit_bytes=96ull<<20;
        sparse_page::PageSource::admit_host_budget(policy,stats,512ull<<20);
        require(scope.limit_bytes==96ull<<20,"expanded hover budget bypassed production pressure");
        stats.limit_bytes=UINT64_MAX;
    }
    {
        SurfacePaintHostMemoryScope scope(32768u);
        sparse_page::PageSource::admit_host_budget(surface_paint_select_host_memory_budget(telemetry,0),stats);
        require(scope.limit_bytes==32768u,"production admission enlarged a smaller private quota");
    }
}
// End standalone CPU regression body.
#include "page_hover/CpuPageFillCommitReplay.hpp"
#include "page_hover/PageParentManifestReplay.hpp"
void cpu_sparse_page_replay(GLuint work, GLuint publish, nlohmann::json& evidence)
{
    evidence["parent_page_manifest"]=page_parent_manifest_replay(work,publish);
    evidence["page_fill_commit_oracle"]=cpu_page_fill_commit_replay(work,publish);
    evidence["predicate_production_oracle"]=cpu_page_predicate_replay::run();
    evidence["large_regional_production_oracle"]=Slic3r::GUI::PageHoverTest::cpu_page_large_oracle_replay::run();
    run_granular_page_reader_tests();
    cpu_page_admission_regression::run();
    evidence["live_gpu_contour_admission_verified"]=true;
    evidence["granular_page_bytes_and_failure_guards"]=true;
    auto& rows = evidence["cases"] = nlohmann::json::array();
    sparse_page_production_host_policy();
    BrushPageFillFixture fixture(work,publish);
    { // Implicit default roots must not read or manufacture physical pages.
        sparse_page::PageSource source(*fixture.owner,fixture.topology);
        const auto result = sparse_page::select(source,{2,0,0,0},0u);
        require(result.members.size()==1 && result.boundaries.empty() && source.page_reads()==0,
            "implicit default Page selection");
    }
    fixture.brush(false);
    require(fixture.owner->current_page_baseline().receipt && fixture.owner->current_page_baseline().page_authority,
        "Page sparse regression requires committed actual GPU WORK");
    sparse_page_query(fixture,"brush",2u,0u,rows);
    const auto brush_receipt = fixture.owner->current_page_baseline().receipt;
    FillMetrics metrics;
    auto first = BrushPageFillFixture::seed(false,3u); first.p0=first.p1=Vec3f(.5f,.5f,0.f);
    auto second = first; second.mode=GpuPaintStrokeBrushMode::Capsule; second.p1=Vec3f(1.2f,.5f,0.f);
    fixture.drag({first,second},metrics);
    sparse_page_query(fixture,"queued_capsule_drag",3u,0u,rows);
    const auto drag_receipt = fixture.owner->current_page_baseline().receipt;
    sparse_page_batch_faults(fixture);
    sparse_page_batch_faults(fixture,true);
    sparse_page_batch_faults(fixture,true,4096u);
    sparse_page_batch_faults(fixture,true,64u);
    sparse_page_batch_faults(fixture,true,1u);
    {
        sparse_page::PageSource old(*fixture.owner,fixture.topology);
        sparse_page_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Undo);
        sparse_expect_rejected([&]{old.check();},"old Page request survived Undo");
        require(fixture.owner->current_page_baseline().receipt==brush_receipt,"Undo exact brush receipt");
        sparse_page_query(fixture,"undo",2u,0u,rows);
        sparse_page_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Redo);
        require(fixture.owner->current_page_baseline().receipt==drag_receipt,"Redo exact drag receipt");
        sparse_expect_rejected([&]{old.check();},"old Page request survived Undo/Redo receipt ABA");
    }
    sparse_page_query(fixture,"redo",3u,0u,rows);
    {
        struct Interrupt { BrushPageFillFixture* fixture; uint64_t calls=0; bool fired=false; bool armed=false; } context{&fixture};
        auto interrupt = [](void* pointer) {
            auto& state=*static_cast<Interrupt*>(pointer);
            if (state.armed && ++state.calls==30u) { state.fired=true; sparse_page_navigate(*state.fixture,GpuPaintCanonicalStoreHistoryDirection::Undo); }
        };
        sparse_page::PageSource source(*fixture.owner,fixture.topology,interrupt,&context);
        const auto seed = sparse_first_seed(source,3u,0u);
        context.calls=0; context.armed=true;
        sparse_expect_rejected([&]{(void)sparse_page::select(source,seed,3u);},"Page changed during traversal was published");
        require(context.fired,"Page traversal did not execute source-change callback");
    }
    // We are now on the brush checkpoint. Commit an island stroke replacing redo.
    fixture.brush(true);
    sparse_page_query(fixture,"branch_replacement",2u,2u,rows);
    GpuPaintCanonicalStoreHistoryPreflight preflight; GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport report;
    require(fixture.owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,preflight,target,report)==
        GpuPaintCanonicalStoreShadowStatus::MissingHistory,"replacement stroke kept the discarded redo branch");
    const auto retained = fixture.owner->current_page_baseline();
    for(const bool memo : {false,true}) {
        bool cancelled=false;
        auto cancel=[](void* value){if(*static_cast<bool*>(value))throw std::runtime_error("memo hit cancellation");};
        sparse_page::PageSource source(*fixture.owner,fixture.topology,cancel,&cancelled,nullptr,memo?32u:48u,256u,memo);
        const auto* root=retained.archive->root(0u);
        require(root && (root->node[1]&7u)==3u,"malformed-generation test needs real mixed Page root");
        const auto valid_token=source.root_token(0u);
        (void)source.children(valid_token&0x7fffffffu);
        const auto reads=source.page_reads();
        (void)source.children(valid_token&0x7fffffffu);
        if(memo) {
            require(source.page_reads()==reads && source.children_memo_hits()>0u,"Page children memo did not avoid a physical read");
            cancelled=true;
            sparse_expect_rejected([&]{(void)source.children(valid_token&0x7fffffffu);},"Page cached children bypassed cancellation");
            cancelled=false;
        }
        auto malformed=root->node; ++malformed[3];
        const auto token=source.node_token(malformed);
        sparse_expect_rejected([&]{(void)source.children(token&0x7fffffffu);},"Page reader accepted a mismatched physical generation");
        malformed=root->node; malformed[1]=2u;
        sparse_expect_rejected([&]{(void)source.node_token(malformed);},"Page reader accepted malformed node kind");
    }
    {
        SurfacePaintHostMemoryScope scope(sparse_page::PageSource::host_limit_bytes);
        {
            sparse_page::PageSource source(*fixture.owner,fixture.topology,nullptr,nullptr,nullptr,32u,256u,true);
            // Synthetic valid-format handles are never dereferenced; push the real group past memo capacity.
            for(uint32_t i=0;i<sparse_page::PageSource::memo_capacity_entries;++i)
                (void)source.node_token({255u,3u,0x40000000u+i,0xf0000000u});
            const auto token=source.root_token(0u);
            const auto group=token&0x7fffffffu;
            require(group>=sparse_page::PageSource::memo_capacity_entries,"memo fallback index not exercised");
            const auto reads=source.page_reads();
            const auto first=source.children(group),second=source.children(group);
            require(first==second && source.page_reads()==reads+2u && source.children_memo_hits()==0u,
                "Page memo capacity fallback skipped exact ordinary reads");
        }
        require(scope.valid,"memo fallback Host ownership invalid");
    }
    {
        bool cancelled=true;
        auto cancel=[](void* pointer){if(*static_cast<bool*>(pointer))throw std::runtime_error("test-owned Page cancellation");};
        sparse_expect_rejected([&]{sparse_page::PageSource source(*fixture.owner,fixture.topology,cancel,&cancelled);},
            "already cancelled Page request was accepted");
        cancelled=false;
        sparse_page::PageSource source(*fixture.owner,fixture.topology,cancel,&cancelled);
        const auto seed=sparse_first_seed(source,2u,0u); cancelled=true;
        sparse_expect_rejected([&]{(void)sparse_page::select(source,seed,2u);},"cancelled Page selection was published");
    }
    {
        struct CancelDuring {uint64_t calls=0;bool armed=false;} context;
        auto cancel=[](void* pointer){
            auto& state=*static_cast<CancelDuring*>(pointer);
            if(state.armed && ++state.calls==30u)throw std::runtime_error("test-owned Page cancellation during traversal");
        };
        sparse_page::PageSource source(*fixture.owner,fixture.topology,cancel,&context);
        const auto seed=sparse_first_seed(source,2u,0u);context.armed=true;
        sparse_expect_rejected([&]{(void)sparse_page::select(source,seed,2u);},"Page cancellation during traversal was published");
        require(context.calls>=30u,"Page traversal did not reach cancellation callback");
    }
    {
        SurfacePaintHostMemoryScope scope(1u);
        bool refused=false;
        try { sparse_page::PageSource source(*fixture.owner,fixture.topology,nullptr,nullptr,nullptr,32u,256u,true); (void)source.root_token(0u); }
        catch(const std::bad_alloc&) { refused=true; }
        require(refused,"Page candidate bypassed private Host memory admission");
    }
    {
        const auto owned=surface_paint_host_memory().stats().used_bytes;
        const auto cursor=fixture.owner->history_cursor(),history=fixture.owner->history_size();
        bool refused=false;
        {
            SurfacePaintHostMemoryScope scope(sparse_page::PageSource::memo_storage_bytes-1u);
            try{sparse_page::PageSource source(*fixture.owner,fixture.topology,nullptr,nullptr,nullptr,32u,256u,true);}
            catch(const std::bad_alloc&){refused=true;}
            require(refused && scope.peak_bytes>0u && scope.rejected_bytes==sparse_page::PageSource::memo_storage_bytes &&
                scope.used_bytes==0u && scope.valid,"memo allocation refusal must retire constructor-owned history");
        }
        require(surface_paint_host_memory().stats().used_bytes==owned &&
            fixture.owner->current_page_baseline().receipt==retained.receipt &&
            fixture.owner->history_cursor()==cursor && fixture.owner->history_size()==history,
            "memo allocation refusal changed committed painting/history or leaked Host ownership");
    }
    require(fixture.owner->current_page_baseline().receipt==retained.receipt &&
        fixture.owner->current_page_baseline().semantic_identity==retained.semantic_identity,
        "failed Page request changed committed painting");
    // Real HeightRange builder + GPU WORK publication on sloped connected faces.
    auto mesh=connected_fill_mesh();
    for(auto& v:mesh.its.vertices){v.x()*=16.f;v.y()*=16.f;v.z()=v.y();}
    BrushPageFillFixture height(work,publish,std::move(mesh));
    GpuPaintStrokeBrushSample sample; sample.cursor_type=TriangleSelector::HEIGHT_RANGE;
    sample.p0=sample.p1=Vec3f(0,0,12);sample.radius=8.f;sample.state_value=2u;
    MeshChunkTree tree;tree.build_from_mesh(height.mesh,PaintChunkBuildParams{});
    GpuPaintPersistentHierarchyWorkingSegment segment;GpuPaintPersistentHierarchySegmentBuildReport build;
    require(gpu_paint_build_height_range_segment(height.mesh,tree,make_surface_paint_transform_metric(Transform3d::Identity()),
        sample,surface_paint_default_precision_contract(),segment,build)==GpuPaintPersistentHierarchySegmentBuildStatus::Success,
        "Page sparse production HeightRange builder");
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    require(gpu_paint_partition_height_range_segment(std::move(segment),batches),"Page sparse height partition");
    GpuPaintPersistentHierarchyWorkingWire wire;GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    for(const auto& batch:batches)require(gpu_paint_append_persistent_hierarchy_working_wire(batch,2u,3u,wire,append,wire_report)==
        GpuPaintPersistentHierarchyWorkingStatus::Success,"Page sparse height wire");
    height.commit_wire(wire,GpuPaintCanonicalPageAuthorityOperation::HeightRange);
    sparse_page_query(height,"height_range",2u,0u,rows);
    const auto height_baseline=height.owner->current_page_baseline();
    GpuPaintStrokeBrushSample capsule;
    capsule.cursor_type=TriangleSelector::SPHERE;capsule.mode=GpuPaintStrokeBrushMode::Capsule;
    capsule.p0=Vec3f(10.f,4.f,4.f);capsule.p1=Vec3f(16.f,4.f,4.f);
    capsule.dir=Vec3f(0.f,1.f,-1.f);capsule.radius=3.f;capsule.state_value=3u;
    capsule.facet_hint=capsule.seed_cell_id=0;
    require(gpu_paint_compute_facet_barycentric(height.mesh,0u,capsule.p0,capsule.hit_barycentric),
        "height then Capsule production source barycentric");
    require(gpu_paint_build_persistent_hierarchy_working_segment(height.mesh,height.topology,height.geometry,capsule,
        surface_paint_default_precision_contract(),segment,build)==GpuPaintPersistentHierarchySegmentBuildStatus::Success,
        "height then Capsule production segment");
    wire={};append={};
    require(gpu_paint_append_persistent_hierarchy_working_wire(segment,3u,3u,wire,append,wire_report)==
        GpuPaintPersistentHierarchyWorkingStatus::Success,"height then Capsule typed wire");
    height.commit_wire(wire,GpuPaintCanonicalPageAuthorityOperation::Brush);
    const auto height_drag_baseline=height.owner->current_page_baseline();
    require(height.owner->history_size()==2u && height_drag_baseline.receipt &&
        height_drag_baseline.receipt->predecessor_page_semantic_identity()==height_baseline.semantic_identity,
        "height then Capsule must retain the real Height8 Page predecessor");
    sparse_page_query(height,"height_then_drag",3u,0u,rows);
    sparse_page_navigate(height,GpuPaintCanonicalStoreHistoryDirection::Undo);
    require(height.owner->current_page_baseline().receipt==height_baseline.receipt &&
        height.owner->current_page_baseline().semantic_identity==height_baseline.semantic_identity,
        "height then Capsule Undo changed predecessor height painting");
    sparse_page_query(height,"height_then_drag_undo",2u,0u,rows);
    sparse_page_navigate(height,GpuPaintCanonicalStoreHistoryDirection::Redo);
    require(height.owner->current_page_baseline().receipt==height_drag_baseline.receipt &&
        height.owner->current_page_baseline().semantic_identity==height_drag_baseline.semantic_identity,
        "height then Capsule Redo did not restore exact committed painting");
    sparse_page_query(height,"height_then_drag_redo",3u,0u,rows);
    evidence["default_roots_verified"]=true;evidence["undo_redo_aba_rejected"]=true;
    evidence["stale_during_traversal_rejected"]=true;evidence["branch_replacement_verified"]=true;
    evidence["malformed_generation_kind_rejected"]=true;evidence["cancellation_verified"]=true;
    evidence["host_admission_verified"]=true;evidence["source_retained_on_failure"]=true;
    for(const char* name : {"default_roots","undo_redo_aba","stale_during_traversal","malformed_generation_kind",
        "cancellation","host_admission","production_host_policy","source_retained_on_failure"})
        rows.push_back({{"name",name},{"passed",true},{"endpoint","cpu_exact_selection"}});
}
}
std::string test_large_regional_oracle_cpu_runtime()
{
    auto report=Slic3r::GUI::PageHoverTest::cpu_page_large_oracle_replay::run();
    report["reference_float_export"]=Slic3r::GUI::PageHoverTest::cpu_page_reference_export_replay::run();
    return report.dump();
}
namespace {nlohmann::json page_parent_render_replay(GLuint,GLuint,const char*,const std::filesystem::path&);}
void test_cpu_sparse_page_runtime(GLuint work, GLuint publish, const char* output,const char* resources)
{
    nlohmann::json evidence={{"schema","gpu_fill_current_page_v1"},{"schema_version",1},{"all_passed",false},{"status","failed"},{"acceptance_complete",false},
        {"endpoint","cpu_exact_selection"},{"source","current committed immutable working Page archive"},
        {"gui_tested",false},{"gpu_outline_tested",false},{"gpu_outline_ready",false},{"cpu_selector_prepared_in_candidate",false},
        {"cpu_full_leaf_graph_prepared",false},{"cpu_sparse_traversal",true}};
    std::exception_ptr failure;
    try {cpu_sparse_page_replay(work,publish,evidence);
        const auto directory=std::filesystem::u8path(output?output:"gpu_paint_cpu_sparse_page_gl_metrics.json").parent_path()/"parent-render-data";
        evidence["parent_page_render"]=page_parent_render_replay(work,publish,resources,directory);
        evidence["status"]="passed";evidence["all_passed"]=true;}
    catch(const std::exception& error){evidence["failure"]=error.what();failure=std::current_exception();}
    const char* path=output?output:"gpu_paint_cpu_sparse_page_gl_metrics.json";
    std::ofstream stream(path,std::ios::binary);stream<<evidence.dump(2)<<'\n';stream.flush();
    require(bool(stream),"write CPU sparse Page metrics");
    if(failure)std::rethrow_exception(failure);
    std::cout<<"CPU sparse current Page lifecycle passed queries="<<evidence["cases"].size()<<'\n';
}
