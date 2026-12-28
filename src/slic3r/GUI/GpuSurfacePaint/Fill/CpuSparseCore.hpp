#pragma once
#include "CpuPageSelection.hpp"
#include "../Rendering/CompactSubdivision.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "CpuPageQueryCosts.hpp"
#include "CpuPageEdgeIndex.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace Slic3r::GUI::PageFill::cpu_sparse {
using Key = std::array<uint32_t, 4>;
using Boundary = std::array<uint32_t, 8>;
using DrawEdge = std::array<uint32_t, 8>;
struct SplitTrail {
    std::array<uint32_t,3> bits{};
    SurfacePaintSubdivision at(unsigned depth) const {
        const unsigned offset=depth*3, word=offset/32, shift=offset%32;
        uint32_t code=bits[word]>>shift;
        if(shift>29)code|=bits[word+1]<<(32-shift);
        return SurfacePaintSubdivision(code&7u);
    }
    void set(unsigned depth,SurfacePaintSubdivision split) {
        const unsigned offset=depth*3, word=offset/32, shift=offset%32;
        bits[word]|=uint32_t(split)<<shift;
        if(shift>29)bits[word+1]|=uint32_t(split)>>(32-shift);
    }
    bool red() const {return bits==std::array<uint32_t,3>{};}
};
struct Source;
struct Predicate {
    virtual ~Predicate() = default;
    virtual bool admissible(const Key& key) const = 0;
    virtual bool admissible(Source&,const Key& key) const {return admissible(key);}
    virtual bool cross(uint32_t from, uint32_t to) const = 0;
    virtual bool filters_members() const { return true; }
    virtual uint32_t max_canonical_depth() const { return 31u; }
    virtual uint32_t max_physical_depth() const { return 31u; }
};
struct Link { uint32_t root = UINT32_MAX; uint8_t edge = 255; bool flip = false; };
struct SourceCacheIdentity {
    const void* owner=nullptr;const void* receipt=nullptr;const void* topology=nullptr;
    bool operator==(const SourceCacheIdentity& other)const noexcept {
        return owner==other.owner&&receipt==other.receipt&&topology==other.topology;
    }
};
struct Source {
    virtual ~Source() = default;
    virtual uint32_t facets() const = 0;
    virtual uint32_t group_count() const = 0;
    virtual uint32_t root_token(uint32_t root) = 0;
    virtual std::array<uint32_t, 4> children(uint32_t group) = 0;
    virtual Link neighbor(uint32_t root, uint32_t edge) = 0;
    virtual void check() = 0;
    virtual void step() { check(); }
    virtual void geometry_step() { step(); }
    virtual void member_progress(uint64_t, uint64_t) {} // Sampled traversal diagnostics only.
    // Only callers holding stable logical keys, never live child/group tokens,
    // may end the local traversal and release its lazy token directory.
    virtual void reset_tokens() {}
    // Sources recycling dense handles must advance this epoch before reset.
    virtual uint64_t token_generation()const noexcept{return 0u;}
    // Final consumer has logical keys; discard query caches but retain source guards.
    virtual void release_query_storage() { reset_tokens(); }
    virtual SourceCacheIdentity cache_identity()const noexcept {return {this,this,this};}
};
struct ContactObserver {
    virtual ~ContactObserver()=default;
    virtual void adaptive_root(uint32_t) {}
    virtual void root_summary(uint32_t root,uint32_t physical_height,uint32_t logical_height)=0;
    virtual void contact(const Key& from,uint32_t edge,const Key& target,uint32_t state,
                         uint32_t t0,uint32_t t1,const DrawEdge& draw)=0;
};
struct SelectionAncestor {
    Key key{};
    SurfacePaintSubdivision split = SurfacePaintSubdivision::Red;
};
struct Selection {
    using Ancestor = SelectionAncestor;
    PagedVector<Key> members;
    PagedVector<Ancestor> ancestors;
    SurfacePaintHostVector<Boundary> boundaries;
    SurfacePaintHostVector<DrawEdge> contours;
    uint64_t summary_count = 0, contact_count = 0, operation_count = 0;
    uint64_t boundary_candidates = 0, boundary_candidate_peak_bytes = 0, boundary_requery_members = 0;
    bool boundary_candidates_used = false, boundary_candidate_retry = false;
    bool adaptive_geometry=false;
};
namespace detail {

constexpr uint32_t Mixed = UINT32_MAX;

using Triangle = std::array<Point, 3>;
constexpr Triangle Root{{{0,0},{D,0},{0,D}}};
inline void require(bool value, const char* reason) {
    if (!value) throw std::runtime_error(reason);
}
inline SurfacePaintSubdivision row_split(const std::array<uint32_t,4>& children) {
    SurfacePaintSubdivision split;
    require(gpu_paint_compact_row_subdivision(children.data(),split),"invalid Page subdivision row");
    return split;
}
template<class Vertex,class Midpoint>
std::array<Vertex,3> split_triangle(const std::array<Vertex,3>& t,SurfacePaintSubdivision split,
    unsigned child,Midpoint midpoint) {
    require(child<surface_paint_subdivision_child_count(split),"inactive Page child");
    const auto s=surface_paint_subdivision_special_side(split);
    const auto &a=t[s],&b=t[(s+1)%3],&c=t[(s+2)%3];
    if(surface_paint_subdivision_split_sides(split)==1)
        return child==0 ? std::array<Vertex,3>{a,b,midpoint(b,c)} : std::array<Vertex,3>{midpoint(b,c),c,a};
    if(child==0)return {a,midpoint(a,b),midpoint(c,a)};
    if(surface_paint_subdivision_split_sides(split)==2)
        return child==1 ? std::array<Vertex,3>{midpoint(a,b),b,midpoint(c,a)} : std::array<Vertex,3>{b,c,midpoint(c,a)};
    if(child==1)return {midpoint(a,b),b,midpoint(b,c)};
    if(child==2)return {midpoint(b,c),c,midpoint(c,a)};
    return {midpoint(a,b),midpoint(b,c),midpoint(c,a)};
}
inline Triangle child_triangle(const Triangle& t,uint32_t child,SurfacePaintSubdivision split=SurfacePaintSubdivision::Red) {
    return split_triangle(t,split,child,[](Point a,Point b)->Point{return {(a[0]+b[0])/2,(a[1]+b[1])/2};});
}
inline uint64_t path(const Key& key) { return uint64_t(key[1]) | (uint64_t(key[2]) << 32); }
// Same root/child-3-first order as the legacy per-level comparator. Valid
// canonical paths use at most 62 bits; the first unequal pair decides order.
inline bool canonical_key_less(const Key& a,const Key& b) noexcept {
    if(a[0]!=b[0])return a[0]<b[0];
    const auto first=path(a),second=path(b);
    const auto different=(first^second)&((uint64_t{1}<<(2u*std::min(a[3],b[3])))-1u);
    if(!different)return a[3]<b[3];
    const auto low=different&(~different+1u);
    const auto pair=low|((low&0x5555555555555555ull)<<1u);
    return (first&pair)>(second&pair);
}

inline SplitTrail trail(Source& source,const Key& key) {
    require(key[3]<=31 && (path(key)>>(2*key[3]))==0,"invalid Page address");
    SplitTrail result;
    if(!key[3])return result;
    auto token=source.root_token(key[0]);
    for(uint32_t depth=0;depth<key[3];++depth) {
        source.geometry_step();
        require((token&0x80000000u)!=0,"Page address descends through a leaf");
        const auto children=source.children(token&0x7fffffffu);
        const auto split=row_split(children);
        const auto child=(path(key)>>(2*depth))&3;
        require(child<surface_paint_subdivision_child_count(split),"inactive Page address");
        result.set(depth,split);token=children[child];
    }
    return result;
}
inline Triangle triangle(const Key& key,const SplitTrail& trail={}) {
    require(key[3] <= 31 && (path(key) >> (2 * key[3])) == 0, "invalid canonical key depth/path");
    Triangle t = Root;
    for (uint32_t i=0; i<key[3]; ++i) t = child_triangle(t,uint32_t((path(key) >> (2*i)) & 3),trail.at(i));
    return t;
}
inline Point point_at(Point a, Point b, uint32_t axis, int64_t value) {
    const int64_t denominator = b[axis]-a[axis];
    require(denominator != 0, "degenerate contact parameter");
    Point p{};
    for (size_t k=0; k<2; ++k) {
        const int64_t numerator = (b[k]-a[k])*(value-a[axis]);
        require(numerator % denominator == 0, "nonintegral contact endpoint");
        p[k] = a[k] + numerator / denominator;
        require(p[k] >= 0 && p[k] <= D, "contact endpoint range");
    }
    return p;
}
inline uint32_t root_edge(Point a, Point b) {
    if (a[1] == 0 && b[1] == 0) return 0;
    if (a[0]+a[1] == D && b[0]+b[1] == D) return 1;
    if (a[0] == 0 && b[0] == 0) return 2;
    return UINT32_MAX;
}
inline int64_t parameter(uint32_t edge, Point p) { return edge == 0 ? p[0] : edge == 1 ? p[1] : D-p[1]; }
inline Point edge_point(uint32_t edge, int64_t t) { return edge == 0 ? Point{t,0} : edge == 1 ? Point{D-t,t} : Point{0,D-t}; }
inline uint32_t local_parameter(Point a, Point b, Point p) {
    const auto axis = a[0] == b[0] ? 1u : 0u;
    const int64_t numerator = (p[axis]-a[axis])*D, denominator = b[axis]-a[axis];
    require(denominator != 0 && numerator % denominator == 0, "nonintegral logical interval");
    const int64_t t = numerator / denominator;
    require(t >= 0 && t <= D, "logical interval range");
    return uint32_t(t);
}
struct KeyHash {
    size_t operator()(const Key& key) const noexcept {
        uint64_t h = 1469598103934665603ull;
        for (const auto v : key) { h ^= v; h *= 1099511628211ull; }
        return size_t(h);
    }
};
template<class T> using Allocator = SurfacePaintHostAllocator<T,SurfacePaintHostMemoryKind::Scratch>;
// A block covers 256 root leaves, or 256 same-depth descendants of one
// logical prefix. Different roots/depths never alias; no full-model ID table.
class VisitedMasks {
    struct Mask { std::array<uint64_t,4> words{}; };
    using Entry = std::pair<const Key, Mask>;
    std::unordered_map<Key, Mask, KeyHash, std::equal_to<Key>, Allocator<Entry>> m_blocks;
    static std::pair<Key,uint32_t> address(const Key& key) {
        if (key[3] == 0u) return {{key[0] >> 8u,0u,0u,0u}, key[0] & 255u};
        require(key[3] <= 31u, "visited logical depth");
        const uint32_t shift = 2u * (key[3] > 4u ? key[3] - 4u : 0u);
        const uint64_t path = uint64_t(key[1]) | (uint64_t(key[2]) << 32u);
        const uint64_t prefix = shift ? path & ((uint64_t(1u) << shift) - 1u) : 0u;
        return {{key[0],uint32_t(prefix),uint32_t(prefix >> 32u),key[3]},uint32_t(path >> shift) & 255u};
    }
public:
    bool contains(const Key& key) const {
        const auto at = address(key); const auto found = m_blocks.find(at.first);
        return found != m_blocks.end() && (found->second.words[at.second / 64u] & (uint64_t(1u) << (at.second % 64u)));
    }
    bool insert(const Key& key) {
        const auto at = address(key); auto& word = m_blocks[at.first].words[at.second / 64u];
        const auto bit = uint64_t(1u) << (at.second % 64u); const bool fresh = (word & bit) == 0u;
        word |= bit; return fresh;
    }
};
struct Summary { uint32_t state = Mixed; uint8_t height = 0, logical_height = 0; bool adaptive=false; uint32_t leaves = 0; };
static_assert(sizeof(Summary)<=12u,"predicate depth proof must not enlarge the summary cache");
// PageSource assigns dense group handles. Lazy fixed blocks avoid one heap
// allocation per group in a large hover; sparse/unusual handles keep the
// original hash fallback. Blocks never move while canonical() recurses.
class Summaries {
public:
    explicit Summaries(bool dense):m_dense(dense){}
    ~Summaries() { clear(); }
    void clear() noexcept {
        for(auto* block:m_blocks)if(block) {
            std::destroy_n(block,block_size);Allocator<Summary>{}.deallocate(block,block_size);
        }
        decltype(m_blocks){}.swap(m_blocks);decltype(m_sparse){}.swap(m_sparse);m_size=0u;
    }
    Summaries(const Summaries&)=delete;Summaries& operator=(const Summaries&)=delete;
    std::pair<Summary&,bool> entry(uint32_t group) {
        if(!m_dense || group/block_size>=4096u) {
            auto entry=m_sparse.try_emplace(group);if(entry.second)++m_size;
            return {entry.first->second,entry.second};
        }
        if (group/block_size >= m_blocks.size()) m_blocks.resize(size_t(group/block_size)+1u, nullptr);
        auto*& block=m_blocks[group/block_size];
        if(!block) {
            static_assert(std::is_nothrow_default_constructible<Summary>::value);
            block=Allocator<Summary>{}.allocate(block_size);
            std::uninitialized_value_construct_n(block,block_size);
        }
        auto& value=block[group%block_size];
        const bool fresh=value.leaves==0u&&value.logical_height==0u;
        if(fresh){value.logical_height=UINT8_MAX;++m_size;}
        return {value,fresh}; // leaves==0 on an existing entry detects cycles.
    }
    uint64_t size()const noexcept{return m_size;}
private:
    static constexpr uint32_t block_size=4096u;
    bool m_dense;uint64_t m_size=0;
    SurfacePaintHostVector<Summary*> m_blocks; // Lazy directory; all blocks remain quota-admitted.
    std::unordered_map<uint32_t,Summary,std::hash<uint32_t>,std::equal_to<uint32_t>,Allocator<std::pair<const uint32_t,Summary>>> m_sparse;
};

// Kept only between a graph-capacity failure and its exact fallback on the
// SAME live Source. It owns no request callback and never survives token reset.
class TraversalWorkspace {
    Source* m_source;
    SourceCacheIdentity m_identity;
    uint64_t m_generation;
    bool m_indexed;
public:
    PageEdgeIndex edge_index;
    Summaries summaries;
    bool adaptive_geometry=false;
    explicit TraversalWorkspace(Source& source,bool indexed=true,uint64_t budget=PageEdgeIndex::limit_bytes)
        :m_source(&source),m_identity(source.cache_identity()),m_generation(source.token_generation()),m_indexed(indexed),
         edge_index(budget),summaries(indexed) {
        surface_paint_host_memory().acquire(sizeof(TraversalWorkspace)+64u,SurfacePaintHostMemoryKind::Scratch);
    }
    ~TraversalWorkspace(){surface_paint_host_memory().release(sizeof(TraversalWorkspace)+64u,SurfacePaintHostMemoryKind::Scratch);}
    TraversalWorkspace(const TraversalWorkspace&)=delete;
    void validate(Source& source,bool indexed)const {
        require(m_source==&source&&m_identity==source.cache_identity()&&m_generation==source.token_generation()&&m_indexed==indexed,
            "traversal workspace Source/handle generation changed");
    }
};

struct Frame { uint32_t token; uint64_t path; uint32_t depth; Triangle triangle; };
struct Contact { Key key; uint32_t state; int64_t lo,hi; };
// Optional scratch stays inside the caller's existing joint Host quota.
inline constexpr uint64_t boundary_candidate_limit_bytes = 96ull << 20;
struct BoundaryCandidate { Boundary boundary; Key opposite; };
static_assert(sizeof(BoundaryCandidate) == 48u);
template<class Contacts, class Check>
inline void validate_coverage(const Contacts& contacts, int64_t lo, int64_t hi, Check&& check) {
    int64_t cursor = lo;
    for (const auto& contact : contacts) {
        check();
        require(contact.lo == cursor && contact.hi > contact.lo,
            "missing or duplicate physical contact coverage");
        cursor = contact.hi;
    }
    require(cursor == hi, "incomplete physical contact coverage");
}
// Only optional candidate pressure permits one clean restart. A partially
// populated recursive summary must never survive that restart.
struct BoundaryCandidatePressure final : std::bad_alloc {
    uint64_t candidates, peak_bytes;
    BoundaryCandidatePressure(uint64_t count,uint64_t peak) noexcept:candidates(count),peak_bytes(peak){}
};
class Traversal {
public:
    explicit Traversal(Source& source, const Predicate* predicate = nullptr, QueryCosts* costs = nullptr,
                       ContactObserver* observer = nullptr, bool indexed_neighbors = false,
                       bool members_only = false, uint64_t index_budget = PageEdgeIndex::limit_bytes,
                       TraversalWorkspace* reusable = nullptr,
                       uint64_t candidate_budget = boundary_candidate_limit_bytes)
        : source(source), predicate(predicate), costs(costs), observer(observer), indexed_neighbors(indexed_neighbors), members_only(members_only),
          owned_workspace(reusable?nullptr:std::make_unique<TraversalWorkspace>(source,indexed_neighbors,index_budget)),
          workspace(reusable?*reusable:*owned_workspace),edge_index(workspace.edge_index),summaries(workspace.summaries),
          candidate_limit(std::min(candidate_budget,boundary_candidate_limit_bytes)) {
        workspace.validate(source,indexed_neighbors);result.adaptive_geometry=workspace.adaptive_geometry;
    }
    Selection run(const Key& seed, uint32_t material) {
        try { return run_impl(seed,material); }
        catch(const std::bad_alloc&) {
            if(!candidates.empty())throw BoundaryCandidatePressure(result.boundary_candidates,result.boundary_candidate_peak_bytes);
            throw;
        }
    }
private:
    Selection run_impl(const Key& seed, uint32_t material) {
        {
        ScopedQueryCost<QueryCosts> timing(costs,&QueryCosts::seed_calls,&QueryCosts::seed_ns);
        source.check();
        check();
        require(material <= kSurfacePaintMaterialCount && seed[0] < source.facets(), "invalid seed material/root");
        require(seed[3]<=31 && (path(seed)>>(2*seed[3]))==0,"invalid seed key");
        uint32_t token = root(seed[0]);
        for (uint32_t depth=0; depth<seed[3]; ++depth) {
            require(canonical(token,depth).state == Mixed, "seed is not canonical");
            const auto children=source.children(token&0x7fffffffu);
            const auto ordinal=(path(seed)>>(2*depth))&3;
            require(ordinal<surface_paint_subdivision_child_count(row_split(children)),"inactive seed child");
            token=children[ordinal];
        }
        require(canonical(token,seed[3]).state == material, "seed is not canonical material leaf");
        visited.insert(seed);
        result.members.push_back(seed);
        }
        // The member vector also owns the BFS queue; no second copy of the frontier.
        // With angle/clip predicates, membership must finish before deciding
        // contours: an inadmissible direct edge can still have a legal detour.
        const bool filtering=predicate&&predicate->filters_members();
        const uint32_t passes = filtering && !members_only ? 2u : 1u;
        collecting_candidates = filtering && !members_only && !observer && candidate_limit != 0u;
        for (uint32_t pass=0; pass<passes; ++pass) {
        if (pass == 1u && collecting_candidates) {
            try { finish_candidates(); break; }
            catch (const std::bad_alloc&) {
                // Output expansion may compete with optional scratch. Retry
                // the original pass only after releasing both partial outputs.
                abandon_candidates();
                SurfacePaintHostVector<Boundary>{}.swap(result.boundaries);
                SurfacePaintHostVector<DrawEdge>{}.swap(result.contours);
            }
        }
        ScopedQueryCost<QueryCosts> timing(costs,
            pass==0u?&QueryCosts::membership_calls:&QueryCosts::boundary_calls,
            pass==0u?&QueryCosts::membership_ns:&QueryCosts::boundary_ns);
        for (size_t index=0; index<result.members.size(); ++index) {
            if(pass==0u && (index&255u)==0u)source.member_progress(index,result.members.size());
            if(costs)++(pass==0u?costs->membership_members:costs->boundary_members);
            if(pass==1u)++result.boundary_requery_members;
            check();
            const Key key = result.members[index];
            const Triangle t = triangle(key,result.adaptive_geometry?trail(source,key):SplitTrail{});
            for (uint32_t edge=0; edge<3; ++edge) {
                check();
                const Point original_a = t[edge], original_b = t[(edge+1)%3];
                Point a = original_a, b = original_b;
                const uint32_t re = root_edge(a,b);
                uint32_t target = key[0];
                Link link;
                int64_t opposite = 0;
                if (re != UINT32_MAX) {
                    link = neighbor(key[0],re);
                    if (link.root == UINT32_MAX) continue; // Production omits open mesh borders.
                    target = link.root;
                    const auto mapped = [&](Point p) { const auto v=parameter(re,p); return edge_point(link.edge,link.flip ? D-v : v); };
                    a = mapped(a); b = mapped(b);
                } else opposite = line(a,b).at(t[(edge+2)%3]);
                touching(target,a,b,opposite);
                const auto axis = line(a,b).axis();
                std::sort(contacts.begin(),contacts.end(),[&](const Contact& x,const Contact& y) {
                    check(); return x.lo < y.lo || (x.lo == y.lo && x.hi < y.hi);
                });
                validate_coverage(contacts,std::min(a[axis],b[axis]),std::max(a[axis],b[axis]),[&]{check();});
                for (const auto& contact : contacts) {
                    check();
                    ++result.contact_count;
                    if(costs)++(pass==0u?costs->membership_contacts:costs->boundary_contacts);
                    if (contact.state == material && (!filtering || pass == 0u)) {
                        if (!filtering) {
                            if (visited.insert(contact.key)) result.members.push_back(contact.key);
                        } else if (!visited.contains(contact.key) &&
                                   (result.adaptive_geometry?predicate->admissible(source,contact.key):predicate->admissible(contact.key)) && predicate->cross(key[0],contact.key[0])) {
                            if (visited.insert(contact.key)) result.members.push_back(contact.key);
                        }
                    }
                    const bool boundary = !members_only && (filtering ? pass == 1u && !visited.contains(contact.key)
                                                    : contact.state != material);
                    const bool candidate = collecting_candidates && pass == 0u && !visited.contains(contact.key);
                    if (boundary || observer || candidate) {
                        Point x = point_at(a,b,axis,contact.lo), y = point_at(a,b,axis,contact.hi);
                        if (re != UINT32_MAX) {
                            const auto mapped = [&](Point p) { const auto v=parameter(link.edge,p); return edge_point(re,link.flip ? D-v : v); };
                            x=mapped(x); y=mapped(y);
                        }
                        const uint32_t t0 = local_parameter(original_a,original_b,x), t1 = local_parameter(original_a,original_b,y);
                        require(t0 != t1, "empty logical interval");
                        const auto draw=draw_edge(key[0],x,y);
                        if(observer)observer->contact(key,edge,contact.key,contact.state,std::min(t0,t1),std::max(t0,t1),draw);
                        if(candidate) remember_candidate({{key[0],key[1],key[2],key[3],edge,
                            std::min(t0,t1),std::max(t0,t1),target},contact.key});
                        if(boundary) {
                            result.boundaries.push_back({key[0],key[1],key[2],key[3],edge,std::min(t0,t1),std::max(t0,t1),target});
                            result.contours.push_back(draw);
                        }
                    }
                }
            }
        }
        if(pass==0u)source.member_progress(result.members.size(),result.members.size());
        }
        {
        ScopedQueryCost<QueryCosts> timing(costs,&QueryCosts::sort_calls,&QueryCosts::sort_ns);
        uint32_t comparisons=0;check();
        std::sort(result.members.begin(),result.members.end(),[&](const Key& a,const Key& b) {
            if((++comparisons&63u)==0u)check();
            return canonical_key_less(a,b);
        });
        check();
        }
        check();
        result.summary_count = summaries.size();
        source.check(); // A complete result must validate the current request unconditionally.
        return std::move(result);
    }
private:
    void abandon_candidates() {
        candidates.clear();
        collecting_candidates = false;
    }
    void remember_candidate(const BoundaryCandidate& candidate) {
        // Fixed-size blocks bound growth and avoid a second full candidate array.
        if (candidates.size() == candidates.capacity() &&
            candidates.retained_bytes() + 1024u*sizeof(BoundaryCandidate) + 65536u > candidate_limit) {
            abandon_candidates();
            return;
        }
        try { candidates.push_back(candidate); }
        catch (const std::bad_alloc&) { abandon_candidates(); return; }
        ++result.boundary_candidates;
        result.boundary_candidate_peak_bytes = std::max(result.boundary_candidate_peak_bytes,candidates.retained_bytes());
    }
    void finish_candidates() {
        ScopedQueryCost<QueryCosts> timing(costs,&QueryCosts::boundary_calls,&QueryCosts::boundary_ns);
        // Membership is now complete: a blocked edge may have a legal detour.
        // Candidate order is the original BFS/member/edge/contact order.
        for (const auto& candidate : candidates) {
            check();
            if (visited.contains(candidate.opposite)) continue;
            const auto& boundary = candidate.boundary;
            const Key key{boundary[0],boundary[1],boundary[2],boundary[3]};
            const auto t = triangle(key,result.adaptive_geometry?trail(source,key):SplitTrail{});
            const auto& a=t[boundary[4]];const auto& b=t[(boundary[4]+1u)%3u];
            const auto point=[&](uint32_t parameter) -> Point {
                return {a[0]+(b[0]-a[0])*int64_t(parameter)/D,
                        a[1]+(b[1]-a[1])*int64_t(parameter)/D};
            };
            const auto x=point(boundary[5]),y=point(boundary[6]);
            result.boundaries.push_back(boundary);
            result.contours.push_back(draw_edge(key[0],x,y));
        }
        result.boundary_candidates_used = true;
        candidates.clear();
    }
    void check() { ++result.operation_count; source.geometry_step(); }
    uint32_t root(uint32_t r) {
        check(); require(r < source.facets(), "source root range");
        const auto token=source.root_token(r);
        const auto proof=canonical(token,0u);
        result.adaptive_geometry|=proof.adaptive;workspace.adaptive_geometry=result.adaptive_geometry;
        if(observer) {
            if(proof.adaptive)observer->adaptive_root(r);
            observer->root_summary(r,proof.height,proof.logical_height);
        }
        return token;
    }
    Summary canonical(uint32_t token, uint32_t depth) {
        if(costs)++costs->canonical_calls;
        check();
        require(depth <= 31, "group depth exceeds 31");
        if (token <= kSurfacePaintMaterialCount) return {token,0,0,false,1u};
        require((token & 0x80000000u) != 0, "invalid source token");
        const uint32_t group = token & 0x7fffffffu;
        require(group < source.group_count(), "missing source group");
        const auto insertion = summaries.entry(group);
        auto& summary = insertion.first;
        if (insertion.second) {
            if(costs)++costs->summary_misses;
            const auto children = source.children(group);
            uint32_t state = Mixed, height = 0, logical_height = 0;uint64_t leaves=0;
            const auto split=row_split(children);
            bool adaptive=split!=SurfacePaintSubdivision::Red;
            const auto arity=surface_paint_subdivision_child_count(split);
            for (size_t i=0; i<arity; ++i) {
                const auto child = canonical(children[i],depth+1);leaves+=child.leaves;adaptive|=child.adaptive;
                height = std::max(height,uint32_t(child.height)+1u);
                logical_height = std::max(logical_height,uint32_t(child.logical_height)+1u);
                state = i == 0 ? child.state : state == child.state ? state : Mixed;
            }
            summary = {state,uint8_t(height),uint8_t(state==Mixed?logical_height:0u),adaptive,
                state==Mixed?uint32_t(std::min(leaves,uint64_t(UINT32_MAX))):1u};
        } else {
            require(summary.leaves!=0u, "source group cycle");
            if(costs)++costs->summary_hits;
        }
        require(summary.height + depth <= 31, "cached group depth exceeds 31");
        // Qualify the whole touched canonical root before any member can be
        // published. Deep redundant physical splits may fold to a legal root;
        // genuine nonuniform depth outside the predicate's domain must reject.
        if(predicate&&depth==0u) {
            require(summary.logical_height<=predicate->max_canonical_depth(),"predicate incompatible canonical depth");
            require(summary.height<=predicate->max_physical_depth(),"predicate incompatible physical depth");
        }
        return summary;
    }
    Link neighbor(uint32_t r, uint32_t e) {
        check();
        const auto link = source.neighbor(r,e);
        if (link.root == UINT32_MAX) {
            require(link.edge == 255 && !link.flip, "invalid open topology");
            return link;
        }
        require(link.root < source.facets() && link.root != r && link.edge < 3, "invalid source topology");
        const auto peer = source.neighbor(link.root,link.edge);
        require(peer.root == r && peer.edge == e && peer.flip == link.flip, "missing reciprocal topology");
        return link;
    }
    void touching(uint32_t r, Point a, Point b, int64_t opposite) {
        contacts.clear();
        const auto l = line(a,b);
        const auto axis = l.axis();
        const auto lo = std::min(a[axis],b[axis]), hi = std::max(a[axis],b[axis]);
        const auto use_index=[&](const PageEdgeIndex::Edges& edges) {
            const bool positive=opposite<0 || (opposite==0 &&
                (l.at(Root[0])>0 || l.at(Root[1])>0 || l.at(Root[2])>0));
            PageEdgeIndex::query(edges,uint32_t(positive),l,uint32_t(lo),uint32_t(hi),
                [&](const IndexedEdge& edge,uint32_t lower,uint32_t upper) {
                    contacts.push_back({{r,uint32_t(edge.path),uint32_t(edge.path>>32u),edge.depth()},edge.state(),lower,upper});
                },[&]{check();});
        };
        if(indexed_neighbors)if(const auto* cached=edge_index.find(r)){use_index(*cached);return;}
        const auto token=root(r);
        if(indexed_neighbors) {
            const auto proof=canonical(token,0u);
            if(proof.state==Mixed) {
                const auto* edges=edge_index.build(r,uint64_t(proof.leaves)*3u,[&](PageEdgeIndex::Edges& output) {
                    std::array<Frame,94> frames{};size_t remaining=1u;frames[0]={token,0u,0u,Root};
                    while(remaining) {
                        check();const auto frame=frames[--remaining];const auto summary=canonical(frame.token,frame.depth);
                        if(summary.state==Mixed) {
                            require(frame.depth<31u && remaining+4u<=frames.size(),"indexed contact depth exceeds 31");
                            const auto children=source.children(frame.token&0x7fffffffu);
                            const auto split=row_split(children);
                            for(uint32_t child=0;child<surface_paint_subdivision_child_count(split);++child)frames[remaining++]={children[child],
                                frame.path|(uint64_t(child)<<(2u*frame.depth)),frame.depth+1u,child_triangle(frame.triangle,child,split)};
                        } else for(uint32_t edge=0;edge<3u;++edge) {
                            const auto a=frame.triangle[edge],b=frame.triangle[(edge+1u)%3u];const auto line_key=line(a,b);
                            const auto edge_axis=line_key.axis();const bool side=line_key.at(frame.triangle[(edge+2u)%3u])>0;
                            const uint32_t tag=frame.depth|(summary.state<<5u)|(uint32_t(side)<<12u);
                            require(output.size()<uint64_t(proof.leaves)*3u,"Page edge index canonical leaf count changed");
                            output.push_back({frame.path,line_key,uint32_t(std::min(a[edge_axis],b[edge_axis])),
                                uint32_t(std::max(a[edge_axis],b[edge_axis])),tag});
                        }
                    }
                },[&]{check();},[&] {
                    const bool released=!candidates.empty();abandon_candidates();return released;
                });
                if(edges){use_index(*edges);return;}
            }
        }
        // DFS remains the bounded fallback for roots whose index cannot be admitted.
        std::array<Frame,94> stack{};
        size_t count = 1;
        stack[0] = {token,0,0,Root};
        while (count) {
            check();
            const Frame frame = stack[--count];
            int64_t minimum = INT64_MAX, maximum = INT64_MIN, axis_minimum = D, axis_maximum = 0;
            for (const Point p : frame.triangle) {
                const auto sign = l.at(p);
                minimum=std::min(minimum,sign); maximum=std::max(maximum,sign);
                axis_minimum=std::min(axis_minimum,p[axis]); axis_maximum=std::max(axis_maximum,p[axis]);
            }
            if (minimum > 0 || maximum < 0 || (opposite > 0 && minimum >= 0) ||
                (opposite < 0 && maximum <= 0) || axis_maximum <= lo || axis_minimum >= hi) continue;
            const auto summary = canonical(frame.token,frame.depth);
            if (summary.state == Mixed) {
                require(frame.depth < 31 && count+4 <= stack.size(), "contact depth exceeds 31");
                const auto children = source.children(frame.token & 0x7fffffffu);
                const auto split=row_split(children);
                for (uint32_t child=0; child<surface_paint_subdivision_child_count(split); ++child)
                    stack[count++] = {children[child],frame.path | (uint64_t(child) << (2*frame.depth)),
                        frame.depth+1,child_triangle(frame.triangle,child,split)};
            } else {
                for (uint32_t edge=0; edge<3; ++edge) {
                    const Point x=frame.triangle[edge], y=frame.triangle[(edge+1)%3];
                    if (l.at(x) != 0 || l.at(y) != 0) continue;
                    const auto lower=std::max(lo,std::min(x[axis],y[axis])), upper=std::min(hi,std::max(x[axis],y[axis]));
                    if (lower < upper) contacts.push_back({{r,uint32_t(frame.path),uint32_t(frame.path >> 32),frame.depth},summary.state,lower,upper});
                }
            }
        }
    }
    Source& source;
    const Predicate* predicate;
    QueryCosts* costs;
    ContactObserver* observer;
    bool indexed_neighbors, members_only;
    std::unique_ptr<TraversalWorkspace> owned_workspace;
    TraversalWorkspace& workspace;
    PageEdgeIndex& edge_index;
    Selection result;
    Summaries& summaries;
    VisitedMasks visited;
    SurfacePaintHostVector<Contact> contacts;
    PagedVector<BoundaryCandidate> candidates;
    uint64_t candidate_limit;
    bool collecting_candidates = false;
};
} // namespace detail
inline Selection select(Source& source, const Key& seed, uint32_t material = 4,
                        const Predicate* predicate = nullptr, QueryCosts* costs = nullptr,
                        ContactObserver* observer = nullptr, bool indexed_neighbors = false,
                        bool members_only = false, uint64_t index_budget = detail::PageEdgeIndex::limit_bytes,
                        detail::TraversalWorkspace* workspace = nullptr,
                        uint64_t candidate_budget = detail::boundary_candidate_limit_bytes) {
    try {
        return detail::Traversal(source,predicate,costs,observer,indexed_neighbors,members_only,index_budget,workspace,candidate_budget).run(seed,material);
    } catch(const detail::BoundaryCandidatePressure& pressure) {
        // The failed Traversal and its optional/mandatory scratch have already
        // unwound. Stable Source handles and completed edge indexes remain valid.
        if(workspace)workspace->summaries.clear();
        source.check();
        auto result=detail::Traversal(source,predicate,costs,observer,indexed_neighbors,members_only,index_budget,workspace,0u).run(seed,material);
        result.boundary_candidate_retry=true;
        result.boundary_candidates=pressure.candidates;result.boundary_candidate_peak_bytes=pressure.peak_bytes;
        return result;
    }
}
}
