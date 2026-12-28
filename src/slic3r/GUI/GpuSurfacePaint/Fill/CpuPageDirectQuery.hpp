#pragma once
#include "CpuSparseCore.hpp"
#include "CpuPageContour.hpp"
#include "CpuPageWholeFaces.hpp"
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace Slic3r::GUI::PageFill::cpu_sparse::direct {
using Row=std::array<uint32_t,4>;
constexpr uint32_t branch=0x80000000u, mask=branch-1u;
struct Unsupported:std::runtime_error {using std::runtime_error::runtime_error;};
struct Cancelled:std::runtime_error {Cancelled():std::runtime_error("direct Page request cancelled") {}};
struct RootInfo {uint32_t token=0,groups=0;};
// A frozen current Page tree decoded to a parent-before-child tape. describe/neighbor/cross/check
// run on the session worker, except check is serialized against the request ledger.
// decode may run concurrently, in disjoint spans.
// Parallel decoders use the shared ledger for private cache allocation and release.
struct SharedLedger;
struct Input {
    virtual ~Input()=default;
    virtual RootInfo describe(uint32_t facet)=0;
    virtual Link neighbor(uint32_t facet,uint32_t edge)=0;
    virtual bool cross(uint32_t from,uint32_t to)=0;
    virtual void decode(uint32_t facet,Row* destination,uint32_t count,uint32_t base,
                        const std::atomic<bool>& cancelled,SharedLedger& ledger) const=0;
    virtual void check()=0;
};
struct Stats {
    uint64_t candidate_roots=0,groups=0,raw_contours=0,selected_members=0;
    const char* phase="admission";
    bool whole_faces=false,index_reused=false;
    uint32_t indexed_splits=0,patch_roots=0;
    uint64_t current_roots=0,physical_pages=0,cold_blocks=0,encoded_blocks=0,canonical_pages=0;
    double plan_ms=0,decode_connect_ms=0,seams_ms=0,members_ms=0,contours_ms=0;
};

// Only variable-size per-root outputs allocate on parallel workers. Serialize
// their ledger operations against the captured session scope, including frees.
// The coordinator performs no other scope mutations until every worker joins.
struct SharedLedger {
    using Clock=std::chrono::steady_clock;
    Input& input;
    std::mutex mutex;
    Clock::time_point last_check{};
    size_t unchecked_growth=0;
    explicit SharedLedger(Input& source):input(source){}
    // Caller holds Guard: both admission and allocator accounting mutate the
    // captured scope. Every allocation still checks its hard ledger quota.
    // Coalesce OS observations for tiny contour outputs; recheck before any
    // large allocation or after at most 64 KiB cumulative small growth / 10 ms.
    // Never check on free; rejection must still release owners.
    void check_locked(bool force,size_t growth=0) {
        constexpr size_t growth_limit=64u*1024u;
        const auto now=Clock::now();
        if(force || now-last_check>=std::chrono::milliseconds(10) ||
           growth>=growth_limit || unchecked_growth>=growth_limit-growth) {
            input.check();last_check=now;unchecked_growth=std::min(growth,growth_limit);
        } else unchecked_growth+=growth;
    }
    SurfacePaintHostMemoryScope* scope=surface_paint_host_memory_scope();
    struct Guard {
        std::unique_lock<std::mutex> lock;
        SurfacePaintHostMemoryScope* previous=surface_paint_host_memory_scope();
        explicit Guard(SharedLedger& ledger):lock(ledger.mutex){surface_paint_host_memory_scope()=ledger.scope;}
        ~Guard(){surface_paint_host_memory_scope()=previous;}
    };
};
template<class T> struct ParallelAllocator {
    using value_type=T;
    SharedLedger* ledger;
    explicit ParallelAllocator(SharedLedger& l):ledger(&l){}
    template<class U> ParallelAllocator(const ParallelAllocator<U>& a):ledger(a.ledger){}
    T* allocate(size_t n){
        // SurfacePaintHostAllocator charges this allowance for each allocation.
        // The regression compares against actual scope charges, including it.
        constexpr size_t ledger_allowance=32u;
        if(n>(std::numeric_limits<size_t>::max()-ledger_allowance)/sizeof(T))throw std::bad_alloc();
        SharedLedger::Guard guard(*ledger);ledger->check_locked(false,n*sizeof(T)+ledger_allowance);
        return SurfacePaintHostAllocator<T,SurfacePaintHostMemoryKind::Scratch>{}.allocate(n);
    }
    void deallocate(T* p,size_t n)noexcept{SharedLedger::Guard guard(*ledger);SurfacePaintHostAllocator<T,SurfacePaintHostMemoryKind::Scratch>{}.deallocate(p,n);}
    template<class U> bool operator==(const ParallelAllocator<U>& a)const noexcept{return ledger==a.ledger;}
    template<class U> bool operator!=(const ParallelAllocator<U>& a)const noexcept{return !(*this==a);}
};

class Query {
    using Clock=std::chrono::steady_clock;
    using Point=detail::Point;
    using Triangle=detail::Triangle;
    using Packed=std::array<uint32_t,4>;
    using Output=std::vector<Packed,ParallelAllocator<Packed>>;
    struct Edge {uint32_t token,id,edge;};
    struct ChildEdge {uint32_t child,edge;};
    struct Sibling {uint32_t a,ae,b,be;};
    struct SubdivisionEdges {
        uint32_t count=0;
        std::array<uint32_t,3> edge_counts{};
        std::array<std::array<ChildEdge,2>,3> down{};
        std::array<Sibling,3> siblings{};
    };
    // Derive the seven tiny topology tables from the same vertex ordering as
    // the selector. Every parent edge is one full child edge or two halves;
    // every internal edge has exactly one oppositely oriented sibling edge.
    static const std::array<SubdivisionEdges,7>& subdivision_edges() {
        static const auto tables=[] {
            std::array<SubdivisionEdges,7> result{};
            for(unsigned kind=0;kind<result.size();++kind) {
                const auto split=static_cast<SurfacePaintSubdivision>(kind);
                auto& table=result[kind];table.count=surface_paint_subdivision_child_count(split);
                std::array<Triangle,4> triangles{};
                for(unsigned c=0;c<table.count;++c)triangles[c]=detail::child_triangle(detail::Root,c,split);
                unsigned siblings=0;
                for(unsigned c=0;c<table.count;++c)for(unsigned e=0;e<3;++e) {
                    const auto a=triangles[c][e],b=triangles[c][(e+1)%3];
                    const auto parent=detail::root_edge(a,b);
                    if(parent!=UINT32_MAX) {
                        auto& n=table.edge_counts[parent];
                        detail::require(n<2 && detail::parameter(parent,a)<detail::parameter(parent,b),
                            "direct Page invalid child edge orientation");
                        table.down[parent][n++]={c,e};
                    }else for(unsigned other=c+1;other<table.count;++other)for(unsigned oe=0;oe<3;++oe) {
                        if(a==triangles[other][(oe+1)%3] && b==triangles[other][oe]) {
                            detail::require(siblings<table.siblings.size(),"direct Page sibling count");
                            table.siblings[siblings++]={c,e,other,oe};
                        }
                    }
                }
                detail::require(siblings==table.count-1,"direct Page incomplete sibling mapping");
                for(unsigned e=0;e<3;++e) {
                    const auto n=table.edge_counts[e];auto& edges=table.down[e];
                    detail::require(n==1 || n==2,"direct Page missing parent edge");
                    const auto start=[&](ChildEdge c){return detail::parameter(e,triangles[c.child][c.edge]);};
                    const auto end=[&](ChildEdge c){return detail::parameter(e,triangles[c.child][(c.edge+1)%3]);};
                    if(n==2 && start(edges[1])<start(edges[0]))std::swap(edges[0],edges[1]);
                    detail::require(start(edges[0])==0 && end(edges[n-1])==detail::D &&
                        (n==1 || (end(edges[0])==detail::D/2 && start(edges[1])==detail::D/2)),
                        "direct Page incomplete parent edge mapping");
                }
            }
            return result;
        }();
        return tables;
    }
    const std::array<SubdivisionEdges,7>& subdivisions=subdivision_edges();
    static unsigned arity(const Row& row){return surface_paint_subdivision_child_count(detail::row_split(row));}
    const SubdivisionEdges& topology(Edge e)const{return subdivisions[unsigned(detail::row_split(groups[e.token&mask]))];}
    struct Root {
        uint32_t facet,token,groups,base=0;
        std::array<Link,3> links{};
        std::array<uint32_t,3> peers{UINT32_MAX,UINT32_MAX,UINT32_MAX};
        std::array<bool,3> crossing{};
        bool internal=true;
        size_t members=0,offset=0,ancestors=0,ancestor_offset=0;
    };
    Input& input;
    const Key seed;
    const uint32_t material;
    const std::atomic<bool>& cancelled;
    const unsigned workers;
    const Clock::time_point deadline;
    mutable SharedLedger ledger;
    SurfacePaintHostVector<Root> roots;
    const WholeFaceIndex* patch_index = nullptr;
    SurfacePaintHostVector<uint8_t> active_components;
    using MapValue=std::pair<const uint32_t,uint32_t>;
    std::unordered_map<uint32_t,uint32_t,std::hash<uint32_t>,std::equal_to<uint32_t>,
        SurfacePaintHostAllocator<MapValue,SurfacePaintHostMemoryKind::Scratch>> indices;
    SurfacePaintHostVector<Row> groups;
    SurfacePaintHostVector<int32_t> parents;
    SurfacePaintHostVector<uint8_t> maybe,selected,leaves;
    SurfacePaintHostVector<uint32_t> jobs;
    SurfacePaintHostVector<Output> outputs;
    uint32_t seed_id=UINT32_MAX;
    std::atomic<uint64_t> raw_count{0};
    static double elapsed(Clock::time_point start){return std::chrono::duration<double,std::milli>(Clock::now()-start).count();}
    void checked() const {
        if(cancelled.load(std::memory_order_relaxed))throw Cancelled();
        detail::require(Clock::now()<deadline,"direct Page request deadline");
        SharedLedger::Guard guard(ledger);ledger.check_locked(false);
    }
    void checkpoint() const {thread_local uint32_t n=0;if((++n&1023u)==0u)checked();}
    void barrier(){checked();SharedLedger::Guard guard(ledger);ledger.check_locked(true);}
    template<class F> void parallel(F&& fn) {
        barrier();
        std::atomic<size_t> next{0};std::atomic<bool> stop{false};
        std::exception_ptr error;std::mutex error_mutex;
        const auto run=[&]{try {
            while(!stop.load(std::memory_order_relaxed)) {
                const auto i=next.fetch_add(1,std::memory_order_relaxed);if(i>=jobs.size())break;
                checked();fn(jobs[i]);
            }
        }catch(...){std::lock_guard<std::mutex> lock(error_mutex);if(!error)error=std::current_exception();stop=true;}};
        std::array<std::thread,7> threads;unsigned launched=0;
        try {for(unsigned i=1;i<std::min<size_t>(workers,jobs.size());++i){threads[launched]=std::thread(run);++launched;}}
        catch(...){stop=true;for(unsigned i=0;i<launched;++i)threads[i].join();throw;}
        run();for(unsigned i=0;i<launched;++i)threads[i].join();
        if(error)std::rethrow_exception(error);barrier();
    }
    uint32_t add(uint32_t facet,RootInfo info) {
        detail::require(roots.size()<UINT32_MAX,"direct Page candidate count");
        const auto index=uint32_t(roots.size());indices.emplace(facet,index);
        roots.push_back({facet,info.token,info.groups});return index;
    }
    // A successful whole-face lookup replaces the sparse decode and seam passes.
    bool plan(Stats& stats, WholeFaceQuery whole) {
        barrier();
        const auto seed_info = input.describe(seed[0]);
        if (seed[0] >= whole.count) whole = {};
        if (whole.index) {
            if (!seed_info.groups) detail::require(seed_info.token == material, "direct Page seed material");
            if (whole.index->matches(whole.count, whole.angle)) {
                stats.index_reused = true;
                return true;
            }
        }
        add(seed[0], seed_info);
        // An angle-rejected face may still be reached through another edge.
        // Only admitted candidates enter the visited map.
        for(size_t i=0;i<roots.size();++i) {
            if (whole.index && i == WholeFaceIndex::probe_size) {
                try {
                    if (whole.index->build(input, whole.count, whole.angle, [&] { checked(); }))
                        return true;
                } catch (const std::bad_alloc&) {
                    // Optional acceleration must not prevent the sparse query.
                    whole.index->clear();
                    barrier();
                }
            }
            const auto facet=roots[i].facet;
            roots[i].internal=input.cross(facet,facet);
            for(uint32_t e=0;e<3;++e) {
                checkpoint();auto link=input.neighbor(facet,e);roots[i].links[e]=link;
                if(link.root==UINT32_MAX)continue;
                detail::require(link.edge<3,"direct Page invalid neighbor edge");
                const auto reverse=input.neighbor(link.root,link.edge);
                if(reverse.root!=facet||reverse.edge!=e||reverse.flip!=link.flip)
                    throw Unsupported("direct Page nonreciprocal topology");
                if(!(roots[i].crossing[e]=input.cross(facet,link.root)))continue;
                if(indices.count(link.root))continue;
                const auto info=input.describe(link.root);
                if(info.token<=kSurfacePaintMaterialCount&&info.token!=material)continue;
                add(link.root,info);
            }
            if((i&4095u)==0u)barrier();
        }
        prepare_roots(stats);
        return false;
    }

    // Keep every split root and the actual faces on its three sides. The
    // original decoder then handles partial contacts and adaptive ancestry
    // without approximating the shape or material of any child triangle.
    void plan_patch(const WholeFaceIndex& index, uint32_t count, Stats& stats) {
        patch_index = &index;
        roots.clear();
        indices.clear();
        const auto retain = [&](uint32_t facet) {
            if (!indices.count(facet)) add(facet, input.describe(facet));
        };
        retain(seed[0]);
        for (const auto facet : index.splits()) {
            checkpoint();
            retain(facet);
            for (uint32_t e = 0; e < 3; ++e) {
                const auto peer = input.neighbor(facet, e);
                if (peer.root != UINT32_MAX) retain(peer.root);
            }
        }
        for (auto& r : roots) {
            checkpoint();
            r.internal = input.cross(r.facet, r.facet);
            for (uint32_t e = 0; e < 3; ++e) {
                const auto link = r.links[e] = input.neighbor(r.facet, e);
                if (link.root != UINT32_MAX) r.crossing[e] = input.cross(r.facet, link.root);
            }
        }
        active_components.resize(count);
        stats.patch_roots = uint32_t(roots.size());
        prepare_roots(stats);
    }

    void prepare_roots(Stats& stats) {
        // Stable source-face/member order, independent of discovery or worker completion.
        std::sort(roots.begin(),roots.end(),[&](const Root& a,const Root& b){checkpoint();return a.facet<b.facet;});
        indices.clear();for(uint32_t i=0;i<roots.size();++i){checkpoint();indices.emplace(roots[i].facet,i);}
        uint64_t count=0;
        for(uint32_t i=0;i<roots.size();++i) {
            checkpoint();auto& r=roots[i];r.base=uint32_t(count);count+=r.groups;
            detail::require(count*4+roots.size()<uint64_t(INT32_MAX),"direct Page index capacity");
            if(r.groups)r.token=branch|r.base;
            else detail::require(r.token<=kSurfacePaintMaterialCount,"direct Page missing mixed census");
            for(uint32_t e=0;e<3;++e){auto it=indices.find(r.links[e].root);if(it!=indices.end())r.peers[e]=it->second;}
            jobs.push_back(i);
        }
        stats.candidate_roots=roots.size();stats.groups=count;
        barrier();groups.resize(size_t(count));
        barrier();parents.resize(size_t(count*4+roots.size()));
        barrier();maybe.resize(size_t(count));selected.resize(size_t(count));leaves.resize(size_t(count+roots.size()));
        outputs.reserve(roots.size());for(size_t i=0;i<roots.size();++i)outputs.emplace_back(ParallelAllocator<Packed>(ledger));
        // In-place ordering avoids stable_sort's unaccounted O(candidate roots) buffer.
        std::sort(jobs.begin(),jobs.end(),[&](uint32_t a,uint32_t b){checkpoint();
            return roots[a].groups!=roots[b].groups ? roots[a].groups>roots[b].groups : a<b;});
        barrier();
    }
    Edge root(uint32_t r,uint32_t e=0)const{return {roots[r].token,uint32_t(groups.size()*4)+r,e};}
    Edge child(Edge p,uint32_t c,uint32_t e=0)const{const auto g=p.token&mask;return {groups[g][c],g*4+c,e};}
    static bool split(Edge e){return e.token>kSurfacePaintMaterialCount;}
    bool has(Edge e)const{return split(e)?maybe[e.token&mask]!=0:e.token==material;}
    Edge edge_descendant(Edge e)const {
        while(split(e)) {
            checkpoint();const auto& table=topology(e);
            if(table.edge_counts[e.edge]==2)break;
            const auto c=table.down[e.edge][0];e=child(e,c.child,c.edge);
        }
        return e;
    }
    Edge half(Edge e,uint32_t h)const{const auto c=topology(e).down[e.edge][h];return child(e,c.child,c.edge);}
    uint32_t find(uint32_t i){while(parents[i]>0){auto p=uint32_t(parents[i]-1);if(parents[p]>0)parents[i]=parents[p];i=p;}return i;}
    uint32_t readonly_find(uint32_t i)const{while(parents[i]>0)i=uint32_t(parents[i]-1);return i;}
    void join(uint32_t a,uint32_t b){a=find(a);b=find(b);if(a==b)return;if(parents[a]>parents[b])std::swap(a,b);
        parents[a]=(parents[a]?parents[a]:-1)+(parents[b]?parents[b]:-1);parents[b]=int32_t(a+1);}
    void merge(Edge a,Edge b,bool flip) {
        checkpoint();if(!has(a)||!has(b))return;
        a=edge_descendant(a);b=edge_descendant(b);
        if(!has(a)||!has(b))return;
        if(split(a)&&split(b)){merge(half(a,0),half(b,flip),flip);merge(half(a,1),half(b,!flip),flip);}
        else if(split(a)){merge(half(a,0),b,flip);merge(half(a,1),b,flip);}
        else if(split(b)){merge(a,half(b,0),flip);merge(a,half(b,1),flip);}
        else join(a.id,b.id);
    }
    void intra(Edge a){checkpoint();if(!split(a)||!has(a))return;
        const auto& table=topology(a);
        for(uint32_t i=0;i<table.count;++i)intra(child(a,i));
        for(uint32_t i=0;i<table.count-1;++i){const auto& s=table.siblings[i];merge(child(a,s.a,s.ae),child(a,s.b,s.be),true);}}
    static bool uniform(const Row& row) {
        if(row[0]>kSurfacePaintMaterialCount)return false;
        for(unsigned c=1;c<arity(row);++c)if(row[c]!=row[0])return false;
        return true;
    }
    void decode_connect(uint32_t r) {
        const auto& value=roots[r];
        if(value.groups){
            input.decode(value.facet,groups.data()+value.base,value.groups,value.base,cancelled,ledger);
            for(uint32_t g=value.base+value.groups;g>value.base;) {
                --g;checkpoint();uint8_t contains=0;
                const auto count=arity(groups[g]);
                for(unsigned c=0;c<count;++c) {
                    auto& token=groups[g][c];
                    if(token>kSurfacePaintMaterialCount)detail::require((token&branch)&& (token&mask)>g && (token&mask)<value.base+value.groups,
                        "direct Page invalid parent-before-child token");
                    if(token>kSurfacePaintMaterialCount){const auto& row=groups[token&mask];
                        if(uniform(row))token=row[0];}
                    contains|=token>kSurfacePaintMaterialCount?maybe[token&mask]:token==material;
                }
                maybe[g]=contains;
            }
            const auto& row=groups[value.base];
            if(uniform(row))roots[r].token=row[0];
        }
        if(value.internal)intra(root(r));
    }
    void connect_across() {
        if (patch_index) {
            // Two distant seam faces with the same label are connected through
            // the uniform portion of the mesh, even if no patch edge joins them.
            decltype(indices) representatives;
            for (uint32_t r = 0; r < roots.size(); ++r) {
                checkpoint();
                if (roots[r].groups || roots[r].token != material) continue;
                const auto label = patch_index->label(roots[r].facet);
                const auto [it, inserted] = representatives.emplace(label, r);
                if (!inserted) join(root(r).id, root(it->second).id);
            }
        }
        for(uint32_t r=0;r<roots.size();++r)for(uint32_t e=0;e<3;++e) {
            checkpoint();const auto peer=roots[r].peers[e];const auto link=roots[r].links[e];
            if(peer!=UINT32_MAX&&peer>r&&roots[r].crossing[e])merge(root(r,e),root(peer,link.edge),link.flip);
        }
        auto edge=root(indices.at(seed[0]));
        for(uint32_t d=0;d<seed[3]&&split(edge);++d) {
            const auto c=uint32_t((detail::path(seed)>>(2*d))&3u);
            detail::require(c<topology(edge).count,"direct Page inactive seed child");edge=child(edge,c);
        }
        detail::require(edge.token==material,"direct Page seed material");seed_id=find(edge.id);
        if (patch_index) {
            for (uint32_t r = 0; r < roots.size(); ++r) {
                checkpoint();
                if (!roots[r].groups && roots[r].token == material && find(root(r).id) == seed_id)
                    active_components[patch_index->label(roots[r].facet)] = 1;
            }
        }
    }
    uint8_t state(Edge a,uint32_t r)const {
        if(r==UINT32_MAX)return 0;
        if(split(a))return selected[a.token&mask];
        return a.id>=groups.size()*4?leaves[groups.size()+r]:(leaves[a.id/4]>>(a.id%4))&1u;
    }
    void mark(uint32_t r) {
        auto edge=root(r);auto& value=roots[r];
        if(!split(edge)){if(has(edge)&&readonly_find(edge.id)==seed_id){leaves[groups.size()+r]=1;++value.members;}return;}
        for(uint32_t g=value.base+value.groups;g>value.base;) {
            --g;checkpoint();if(!maybe[g])continue;uint8_t states=0,bits=0;
            for(uint32_t c=0;c<arity(groups[g]);++c){auto token=groups[g][c];unsigned s=0;
                if(token>kSurfacePaintMaterialCount)s=selected[token&mask];
                else if(token==material&&readonly_find(g*4+c)==seed_id){s=1;bits|=uint8_t(1u<<c);++value.members;}
                states|=uint8_t(1u<<s);
            }
            selected[g]=states==1?0u:states==2?1u:2u;leaves[g]=bits;
            if(selected[g] && detail::row_split(groups[g])!=SurfacePaintSubdivision::Red)++value.ancestors;
        }
    }
    void members(uint32_t r,Edge a,uint32_t depth,uint64_t path,PagedVector<Key>::iterator& out,
                 PagedVector<SelectionAncestor>::iterator& ancestors) {
        checkpoint();if(!state(a,r))return;
        const Key key{roots[r].facet,uint32_t(path),uint32_t(path>>32),depth};
        if(!split(a)){*out++=key;return;}
        detail::require(depth<31,"direct Page member depth");
        const auto kind=detail::row_split(groups[a.token&mask]);
        if(kind!=SurfacePaintSubdivision::Red)*ancestors++={key,kind};
        for(uint32_t i=surface_paint_subdivision_child_count(kind);i>0;){--i;
            members(r,child(a,i),depth+1,path|(uint64_t(i)<<(2*depth)),out,ancestors);}
    }
    struct Port {uint32_t r;Point a,b;};
    static Port port(uint32_t r,Point a,Point b){return {r,a,b};}
    // Four endpoint coordinates still occupy 16 bytes. The source facet is
    // implicit in the per-root output; oblique adaptive edges need no rounding
    // and no restriction to the three orientations of Red subdivision.
    static Point first(const Packed& p){return {p[0],p[1]};}
    static Point last(const Packed& p){return {p[2],p[3]};}
    static Packed pack(Point a,Point b){return {uint32_t(a[0]),uint32_t(a[1]),uint32_t(b[0]),uint32_t(b[1])};}
    static bool coalesce(Packed& prior,const Packed& next) {
        if(first(next)>last(prior) || first(prior)>last(next) ||
            !(detail::line(first(prior),last(prior))==detail::line(first(next),last(next))))return false;
        prior=pack(std::min(first(prior),first(next)),std::max(last(prior),last(next)));return true;
    }
    void emit(const Port& p,int64_t lo,int64_t hi) {
        const auto point=[&](int64_t t) {
            Point result{};
            for(unsigned k=0;k<2;++k) {
                const auto numerator=(p.b[k]-p.a[k])*t;
                detail::require(numerator%detail::D==0,"direct Page nonintegral boundary endpoint");
                result[k]=p.a[k]+numerator/detail::D;
                detail::require(result[k]>=0 && result[k]<=detail::D,"direct Page boundary endpoint range");
            }
            return result;
        };
        auto a=point(lo),b=point(hi);if(b<a)std::swap(a,b);
        detail::require(a<b,"direct Page empty boundary interval");
        const auto row=pack(a,b);auto& output=outputs[p.r];
        if(!output.empty() && coalesce(output.back(),row))return;
        if(raw_count.fetch_add(1,std::memory_order_relaxed)>=ContourLimits::data_bytes/ContourLimits::edge_bytes)
            throw Unsupported("direct Page contour capacity");
        output.push_back(row);
    }
    void cut(Edge a,Edge b,bool flip,const Port& ap,const Port& bp,uint32_t owner,int64_t lo=0,int64_t hi=detail::D) {
        checkpoint();auto as=state(a,ap.r),bs=state(b,bp.r);if(as==bs&&as!=2)return;
        // A mixed node can leave this edge intact. Descend without halving its
        // interval; only a genuinely bisected edge consumes a dyadic step.
        if(as==2){a=edge_descendant(a);as=state(a,ap.r);}
        if(bs==2){b=edge_descendant(b);bs=state(b,bp.r);}
        if(as==bs&&as!=2)return;
        const bool am=as==2,bm=bs==2;
        if(!am&&!bm){const auto& p=as?ap:bp;if(p.r==owner)emit(p,lo,hi);return;}
        const auto mid=(lo+hi)/2;detail::require(lo<mid&&mid<hi,"direct Page unaligned subdivision");
        cut(am?half(a,0):a,bm?half(b,flip):b,flip,ap,bp,owner,lo,mid);
        cut(am?half(a,1):a,bm?half(b,!flip):b,flip,ap,bp,owner,mid,hi);
    }
    void inner_cut(uint32_t r,Edge a,const Triangle& t) {
        checkpoint();if(state(a,r)!=2)return;Triangle children[4];
        const auto kind=detail::row_split(groups[a.token&mask]);const auto& table=topology(a);
        for(uint32_t c=0;c<table.count;++c){children[c]=detail::child_triangle(t,c,kind);inner_cut(r,child(a,c),children[c]);}
        for(uint32_t i=0;i<table.count-1;++i){const auto& s=table.siblings[i];
            auto p=port(r,children[s.a][s.ae],children[s.a][(s.ae+1)%3]);cut(child(a,s.a,s.ae),child(a,s.b,s.be),true,p,p,r);}
    }
    void contour(uint32_t r) {
        inner_cut(r,root(r),detail::Root);
        for(uint32_t e=0;e<3;++e){const auto link=roots[r].links[e];
            // Match old exact queries: mesh openings have no opposite contact.
            // A real, excluded neighbor has an unselected opposite contact.
            if(link.root==UINT32_MAX)continue;const auto peer=roots[r].peers[e];
            // An omitted uniform neighbor may be selected through this patch.
            if (peer == UINT32_MAX && patch_index && active_components[patch_index->label(link.root)]) continue;
            const auto opposite=peer==UINT32_MAX?Edge{0,0,link.edge}:root(peer,link.edge);
            const auto& t=detail::Root;const auto be=link.edge;
            cut(root(r,e),opposite,link.flip,port(r,t[e],t[(e+1)%3]),
                port(peer,t[link.flip?(be+1)%3:be],t[link.flip?be:(be+1)%3]),r);
        }
        auto& out=outputs[r];uint32_t comparisons=0;
        std::sort(out.begin(),out.end(),[&](const Packed& a,const Packed& b){
            if((++comparisons&4095u)==0)checked();
            const auto x=detail::line(first(a),last(a)),y=detail::line(first(b),last(b));
            return x==y?first(a)<first(b):x<y;});
        size_t n=0;for(const auto& edge:out){checkpoint();
            if(n && coalesce(out[n-1],edge))continue;
            out[n++]=edge;
        }out.resize(n);
    }
public:
    Query(Input& input,Key seed,uint32_t material,const std::atomic<bool>& cancelled,unsigned workers,
          Clock::time_point absolute_deadline=Clock::time_point::max())
        :input(input),seed(seed),material(material),cancelled(cancelled),workers(std::clamp(workers,1u,8u)),
         deadline(std::min(Clock::now()+std::chrono::seconds(30),absolute_deadline)),ledger(input){}
    Selection run(Stats& stats,bool members_only=false,WholeFaceQuery whole={}) {
        struct Phase {
            Stats& stats; double& duration; Clock::time_point start=Clock::now();
            Phase(Stats& s,const char* name,double& time):stats(s),duration(time){stats.phase=name;}
            ~Phase(){duration=elapsed(start);}
        };
        stats.index_reused = false;
        stats.indexed_splits = stats.patch_roots = 0;
        {
            Phase phase(stats, "plan", stats.plan_ms);
            stats.whole_faces = plan(stats, whole);
            if (stats.whole_faces) {
                stats.indexed_splits = uint32_t(whole.index->splits().size());
                if (whole.index->needs_patch(seed[0])) plan_patch(*whole.index, whole.count, stats);
            }
        }
        if (stats.whole_faces && !patch_index) {
            Phase phase(stats, "members", stats.members_ms);
            auto result = whole.index->select(seed[0], members_only, input, [&] { checked(); });
            stats.candidate_roots = stats.selected_members = result.members.size();
            stats.raw_contours = result.contours.size();
            barrier();
            stats.phase = "complete";
            return result;
        }
        {Phase phase(stats,"decode_connect",stats.decode_connect_ms);parallel([&](uint32_t r){decode_connect(r);});}
        {Phase phase(stats,"seams",stats.seams_ms);connect_across();barrier();}
        Selection result;
        {
            Phase phase(stats,"members",stats.members_ms);
            parallel([&](uint32_t r){mark(r);});
            size_t count=0,ancestor_count=0;
            for(auto& r:roots){r.offset=count;count+=r.members;r.ancestor_offset=ancestor_count;ancestor_count+=r.ancestors;}
            stats.selected_members=count;
            // Membership is fixed; union-find storage is no longer needed by emission or contours.
            SurfacePaintHostVector<int32_t>().swap(parents);
            SurfacePaintHostVector<uint8_t>().swap(maybe);
            barrier();result.members.resize(count);result.ancestors.resize(ancestor_count);
            result.adaptive_geometry=ancestor_count!=0;
            auto begin=result.members.begin();auto ancestors=result.ancestors.begin();
            parallel([&](uint32_t r){auto it=begin+roots[r].offset;auto ancestor=ancestors+roots[r].ancestor_offset;
                members(r,root(r),0,0,it,ancestor);
                detail::require(size_t(it-begin)==roots[r].offset+roots[r].members,"direct Page member census");
                detail::require(size_t(ancestor-ancestors)==roots[r].ancestor_offset+roots[r].ancestors,"direct Page ancestor census");});
        }
        if(!members_only) {
            Phase phase(stats,"contours",stats.contours_ms);
            parallel([&](uint32_t r){contour(r);});
            size_t rows=0;for(auto& r:roots){r.offset=rows;rows+=outputs[&r-roots.data()].size();}
            detail::require(rows<=ContourLimits::data_bytes/ContourLimits::edge_bytes,"direct Page contour capacity");barrier();result.contours.resize(rows);
            parallel([&](uint32_t r){size_t at=roots[r].offset;for(const auto& e:outputs[r]){checkpoint();
                result.contours[at++]=detail::draw_edge(roots[r].facet,first(e),last(e));}});
            stats.raw_contours=raw_count;
        }
        if (patch_index) {
            const auto started = Clock::now();
            stats.phase = "expand";
            result = patch_index->select(seed[0], members_only, input, [&] { checked(); },
                                         active_components, std::move(result));
            stats.members_ms += elapsed(started);
            stats.selected_members = result.members.size();
            stats.raw_contours = result.contours.size();
        }
        barrier();stats.phase="complete";return result;
    }
};
inline Selection query(Input& input,Key seed,uint32_t material,const std::atomic<bool>& cancelled,Stats& stats,
                       unsigned workers=std::thread::hardware_concurrency(),WholeFaceQuery whole={}) {
    detail::require(material<=kSurfacePaintMaterialCount&&seed[3]<=31,"direct Page invalid seed");
    return Query(input,seed,material,cancelled,workers).run(stats,false,whole);
}
inline Selection query_members(Input& input,Key seed,uint32_t material,const std::atomic<bool>& cancelled,Stats& stats,
    unsigned workers=std::thread::hardware_concurrency(),
    std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max(),
    WholeFaceQuery whole={}) {
    detail::require(material<=kSurfacePaintMaterialCount&&seed[3]<=31,"direct Page invalid seed");
    return Query(input,seed,material,cancelled,workers,deadline).run(stats,true,whole);
}
} // namespace Slic3r::GUI::PageFill::cpu_sparse::direct
