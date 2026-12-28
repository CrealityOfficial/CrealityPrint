#pragma once
#include "CpuPagePredicate.hpp"
#include <cassert>
#include <memory>
#include <type_traits>

namespace Slic3r::GUI::PageFill::cpu_sparse {
// A complete same-material component's parameter-independent contacts. The
// owner keeps this graph, old results and fresh queries in one joint Host scope.
// No request callback, PageSource token, visited set or final answer is retained.
class RegionGraph {
public:
    static constexpr uint64_t cache_limit_bytes=256ull<<20;
    struct Binding {
        std::shared_ptr<const TriangleMesh> geometry;
        std::shared_ptr<const void> authority;
        void(*check_current)(const void*)=nullptr;
    };
    struct Stats {
        uint64_t cache_bytes=0,peak_cache_bytes=0,nodes=0,contacts=0,builds=0,queries=0;
        uint64_t binding_checks=0,identity_checks=0,source_steps=0;
        uint32_t max_physical_height=0,max_logical_height=0;
    };
    explicit RegionGraph(Binding binding,uint64_t cap=cache_limit_bytes)
        :m_binding(std::move(binding)),m_cap(cap),m_scope(surface_paint_host_memory_scope()),
         m_node_limit(cap<=(32ull<<20)?max_nodes/4u:cap<=(64ull<<20)?max_nodes/2u:max_nodes) {
        detail::require(m_binding.geometry&&m_binding.authority&&m_binding.check_current&&m_scope,
            "region graph requires strong geometry/authority and a joint Host scope");
        detail::require(cap<=cache_limit_bytes&&cap>=control_bytes(),"region graph invalid cache cap");
        surface_paint_host_memory().acquire(control_bytes(),SurfacePaintHostMemoryKind::Directory);
        m_stats.cache_bytes=m_stats.peak_cache_bytes=control_bytes();
    }
    ~RegionGraph() {
        // Destruction under an unrelated fresh TLS scope would mischarge old allocations.
        assert(!surface_paint_host_memory_scope()||surface_paint_host_memory_scope()==m_scope);
        clear_storage();surface_paint_host_memory().release(control_bytes(),SurfacePaintHostMemoryKind::Directory);
    }
    RegionGraph(const RegionGraph&)=delete;
    RegionGraph& operator=(const RegionGraph&)=delete;
    bool ready()const noexcept{return m_ready;}
    Stats stats()const noexcept{return m_stats;}
    void clear() {joint_scope();clear_storage();}

    void build(Source& source,const Key& seed,uint32_t material=4u,QueryCosts* costs=nullptr,
               detail::TraversalWorkspace* workspace=nullptr) {
        joint_scope();detail::require(!m_ready,"clear the previous region graph before rebuilding");
        ++m_stats.builds;m_identity=source.cache_identity();m_material=material;
        try {
            guard(source);allocate(m_index,lookup_slots());std::fill_n(m_index.data,lookup_slots(),UINT32_MAX);
            allocate(m_sorted,m_node_limit);
            GeometryPredicate geometry(*m_binding.geometry,-1.f,{0.f,0.f,0.f,0.f},false);
            Builder observer(*this,source,geometry);
            // This is real cold work, included by the caller in the first query endpoint.
            auto complete=cpu_sparse::select(source,seed,material,nullptr,costs,&observer,true,false,
                detail::PageEdgeIndex::limit_bytes,workspace);
            for(size_t i=0;i<complete.members.size();++i) {
                step(source);const auto id=ensure(source,complete.members[i],geometry);
                detail::require(id!=UINT32_MAX&&!node(id).member,"region graph duplicate or missing canonical member");
                node(id).member=1u;m_sorted.data[i]=id;
            }
            detail::require(complete.members.size()==m_stats.nodes,"region graph material closure is incomplete");
            for(uint32_t id=0;id<m_stats.nodes;++id) {
                step(source);detail::require(node(id).member==1u,"region graph unclosed same-material contact");
                for(const auto& edge:node(id).edges)for(uint32_t i=0;i<edge.count;++i) {
                    step(source);const auto& contact=at(edge.first+i);
                    detail::require(contact.target==UINT32_MAX||
                        (contact.target<m_stats.nodes&&node(contact.target).member==1u),"region graph outgoing material closure");
                }
            }
            m_original_boundaries=complete.boundaries.size();guard(source);m_ready=true;
        }catch(...) {clear_storage();throw;}
    }

    Selection select(Source& source,const Key& seed,uint32_t material,float angle,
                     std::array<float,4> plane,bool clip_active,QueryCosts* costs=nullptr,
                     PredicateCosts* predicate_costs=nullptr) {
        joint_scope();++m_stats.queries;guard(source);
        detail::require(m_ready&&material==m_material,"region graph is not a ready matching material component");
        // Proofs cover every root touched by the complete build, including
        // collapsed physical ancestors and non-material boundary neighbors.
        detail::require(m_stats.max_physical_height<=31u,"region graph predicate incompatible physical depth");
        detail::require(m_stats.max_logical_height<=kSurfacePaintMaxLevel,"region graph predicate incompatible canonical depth");
        detail::require(std::isfinite(angle),"region graph invalid angle");
        for(float value:plane)detail::require(std::isfinite(value),"region graph invalid clipping plane");
        const bool angle_active=angle>=-EPSILON;
        const double threshold=(angle<0.f?-1.:std::cos(double(Geometry::deg2rad(angle))))-EPSILON;
        SurfacePaintHostVector<uint8_t> visited;
        SurfacePaintHostVector<uint32_t> queue;
        Selection result;
        {
            detail::ScopedQueryCost<QueryCosts> timing(costs,&QueryCosts::seed_calls,&QueryCosts::seed_ns);
            const auto start=find(source,seed);
            detail::require(start!=UINT32_MAX,"region graph seed outside its complete component");
            visited.resize(size_t(m_stats.nodes),0u);queue.reserve(size_t(m_stats.nodes));
            visited[start]=1u;queue.push_back(start); // Preserve production's clipped-seed exception.
        }
        guard(source);
        {
            detail::ScopedQueryCost<QueryCosts> timing(costs,&QueryCosts::membership_calls,&QueryCosts::membership_ns);
            for(size_t q=0;q<queue.size();++q) {
                step(source,&result);if(costs)++costs->membership_members;
                const auto& current=node(queue[q]);
                for(const auto& edge:current.edges)for(uint32_t i=0;i<edge.count;++i) {
                    step(source,&result);++result.contact_count;if(costs)++costs->membership_contacts;
                    const auto& contact=at(edge.first+i);
                    if(contact.target==UINT32_MAX||visited[contact.target])continue;
                    bool accepted=true;
                    {
                        detail::ScopedQueryCost<PredicateCosts> timing(predicate_costs,&PredicateCosts::admissible_calls,&PredicateCosts::admissible_ns);
                        if(clip_active) {
                            const Vec3f normal(plane[0],plane[1],plane[2]);const float offset=-plane[3];
                            const auto& target=node(contact.target);
                            for(size_t v=0;v<3u;++v) {
                                const Vec3f point(target.vertices[v*3],target.vertices[v*3+1],target.vertices[v*3+2]);
                                if(normal.dot(point)-offset>0.f){accepted=false;break;}
                            }
                        }
                    }
                    if(accepted) {
                        detail::ScopedQueryCost<PredicateCosts> timing(predicate_costs,&PredicateCosts::cross_calls,&PredicateCosts::cross_ns);
                        accepted=!angle_active||!(contact.weight<threshold);
                    }
                    if(accepted){visited[contact.target]=1u;queue.push_back(contact.target);}
                }
            }
        }
        guard(source);
        {
            detail::ScopedQueryCost<QueryCosts> timing(costs,&QueryCosts::boundary_calls,&QueryCosts::boundary_ns);
            result.boundaries.reserve(m_original_boundaries);result.contours.reserve(m_original_boundaries);
            for(uint32_t id:queue) {
                step(source,&result);if(costs)++costs->boundary_members;
                const auto& current=node(id);
                for(uint32_t e=0;e<3u;++e) {
                    const auto& edge=current.edges[e];
                    for(uint32_t i=0;i<edge.count;++i) {
                        step(source,&result);++result.contact_count;if(costs)++costs->boundary_contacts;
                        const auto& contact=at(edge.first+i);
                        if(contact.target!=UINT32_MAX&&visited[contact.target])continue;
                        result.boundaries.push_back({current.key[0],current.key[1],current.key[2],current.key[3],e,
                                                     contact.t0,contact.t1,contact.other_root});
                        result.contours.push_back({current.key[0],contact.x0,contact.y0,contact.x1,contact.y1,0u,0u,0u});
                    }
                }
            }
        }
        guard(source);
        {
            // This phase is linear emission in the already qualified canonical order.
            detail::ScopedQueryCost<QueryCosts> timing(costs,&QueryCosts::sort_calls,&QueryCosts::sort_ns);
            result.members.reserve(queue.size());
            for(uint32_t rank=0;rank<m_stats.nodes;++rank) {
                step(source,&result);const auto id=m_sorted.data[rank];
                if(visited[id])result.members.push_back(node(id).key);
            }
        }
        guard(source);return result;
    }
private:
    struct Edge {
        uint32_t first=0,count=0;
        Edge() noexcept = default;
    };
    struct Node {
        Key key{};std::array<float,9> vertices{};std::array<Edge,3> edges{};
        std::array<float,3> normal{};uint32_t member=0;
        Node() noexcept = default;
    };
    struct Contact {
        uint32_t target=UINT32_MAX,other_root=UINT32_MAX,t0=0,t1=0,x0=0,y0=0,x1=0,y1=0;float weight=0.f;
        Contact() noexcept = default;
    };
    static_assert(sizeof(Node)==92u&&sizeof(Contact)==36u,"region graph layout/cap changed");
    static constexpr uint32_t node_chunk=1024u,contact_chunk=4096u;
    static constexpr uint32_t max_nodes=1u<<20,index_slots=1u<<21,max_contacts=1u<<22;
    static_assert(max_nodes%node_chunk==0u && max_contacts%contact_chunk==0u);
    static_assert((index_slots&(index_slots-1u))==0u && index_slots>=2u*max_nodes);
    // Payload totals 240 MiB; the remaining capacity covers blocks and allocator/control overhead.
    static_assert(uint64_t(max_nodes)*sizeof(Node)+uint64_t(max_contacts)*sizeof(Contact)+
        uint64_t(index_slots+max_nodes)*sizeof(uint32_t)<cache_limit_bytes);
    template<class T> struct Block {
        T* data=nullptr;size_t count=0;
        ~Block(){reset();}
        void make(size_t n) {
            static_assert(std::is_nothrow_default_constructible<T>::value);
            data=SurfacePaintHostAllocator<T,SurfacePaintHostMemoryKind::Directory>{}.allocate(n);count=n;
            std::uninitialized_value_construct_n(data,n);
        }
        void reset()noexcept {
            if(data){std::destroy_n(data,count);SurfacePaintHostAllocator<T,SurfacePaintHostMemoryKind::Directory>{}.deallocate(data,count);data=nullptr;count=0;}
        }
        Block()=default;Block(const Block&)=delete;Block& operator=(const Block&)=delete;
    };
    static constexpr uint64_t control_bytes(){return sizeof(RegionGraph)+32u;}
    template<class T> void allocate(Block<T>& block,size_t count) {
        const uint64_t bytes=uint64_t(count)*sizeof(T)+32u;
        detail::require(bytes<=m_cap&&m_stats.cache_bytes<=m_cap-bytes,"region graph cache cap");
        block.make(count);m_stats.cache_bytes+=bytes;m_stats.peak_cache_bytes=std::max(m_stats.peak_cache_bytes,m_stats.cache_bytes);
    }
    void joint_scope()const {
        detail::require(surface_paint_host_memory_scope()==m_scope,"region graph requires its original joint Host scope");
    }
    void step(Source& source,Selection* result=nullptr) {
        ++m_stats.source_steps;if(result)++result->operation_count;source.geometry_step();
    }
    void guard(Source& source) {
        ++m_stats.identity_checks;detail::require(source.cache_identity()==m_identity,"region graph source identity changed");
        ++m_stats.source_steps;source.check();++m_stats.binding_checks;m_binding.check_current(m_binding.authority.get());
    }
    Node& node(uint32_t id){return m_nodes[id/node_chunk].data[id%node_chunk];}
    const Node& node(uint32_t id)const{return m_nodes[id/node_chunk].data[id%node_chunk];}
    Contact& at(uint32_t id){return m_contacts[id/contact_chunk].data[id%contact_chunk];}
    // A 32/64 MiB cache must not prepay the 256 MiB tier's 12 MiB index.
    // Node + hash/sort storage alone uses >=128 bytes per maximum node;
    // these lower tiers therefore cannot exclude an otherwise fitting graph.
    uint32_t lookup_slots() const noexcept { return 2u*m_node_limit; }
    uint32_t find(Source& source,const Key& key) {
        uint32_t slot=uint32_t(detail::KeyHash{}(key))&(lookup_slots()-1u);
        for(uint32_t n=0;n<lookup_slots();++n,slot=(slot+1u)&(lookup_slots()-1u)) {
            step(source);const auto id=m_index.data[slot];
            if(id==UINT32_MAX||node(id).key==key)return id;
        }
        throw std::runtime_error("region graph index full");
    }
    uint32_t ensure(Source& source,const Key& key,const GeometryPredicate& geometry) {
        uint32_t slot=uint32_t(detail::KeyHash{}(key))&(lookup_slots()-1u);
        for(uint32_t n=0;n<lookup_slots();++n,slot=(slot+1u)&(lookup_slots()-1u)) {
            step(source);const auto id=m_index.data[slot];
            if(id!=UINT32_MAX){if(node(id).key==key)return id;continue;}
            detail::require(m_stats.nodes<m_node_limit,"region graph node capacity");
            const auto fresh=uint32_t(m_stats.nodes);auto& chunk=m_nodes[fresh/node_chunk];
            if(!chunk.data)allocate(chunk,node_chunk);
            auto& value=node(fresh);value.key=key;
            const auto vertices=geometry.leaf_vertices(key);
            for(size_t v=0;v<3u;++v)for(size_t k=0;k<3u;++k)value.vertices[v*3u+k]=vertices[v][int(k)];
            const auto normal=geometry.normal(key[0]);
            value.normal={normal.x(),normal.y(),normal.z()};step(source);
            m_index.data[slot]=fresh;++m_stats.nodes;return fresh;
        }
        throw std::runtime_error("region graph index full");
    }
    struct Builder final:ContactObserver {
        RegionGraph& graph;Source& source;const GeometryPredicate& geometry;
        Builder(RegionGraph& graph,Source& source,const GeometryPredicate& geometry)
            :graph(graph),source(source),geometry(geometry){}
        void adaptive_root(uint32_t) override {
            throw std::runtime_error("region graph predicate incompatible adaptive geometry");
        }
        void root_summary(uint32_t,uint32_t physical,uint32_t logical)override {
            graph.m_stats.max_physical_height=std::max(graph.m_stats.max_physical_height,physical);
            graph.m_stats.max_logical_height=std::max(graph.m_stats.max_logical_height,logical);
        }
        void contact(const Key& from,uint32_t edge,const Key& target,uint32_t state,
                     uint32_t t0,uint32_t t1,const DrawEdge& draw)override {
            graph.step(source);
            detail::require(edge<3u&&state<=kSurfacePaintMaterialCount&&t0<t1&&draw[0]==from[0]&&(draw[1]<draw[3] || (draw[1]==draw[3] && draw[2]<draw[4])),
                "region graph malformed observed contact");
            const auto from_id=graph.ensure(source,from,geometry);
            const auto target_id=state==graph.m_material?graph.ensure(source,target,geometry):UINT32_MAX;
            auto& range=graph.node(from_id).edges[edge];
            if(!range.count){range.first=uint32_t(graph.m_stats.contacts);}
            detail::require(range.first+range.count==graph.m_stats.contacts,
                "region graph contacts are not contiguous exact edge intervals");
            const auto next=uint32_t(graph.m_stats.contacts);
            detail::require(next/contact_chunk<graph.m_contacts.size(),"region graph contact capacity");
            auto& block=graph.m_contacts[next/contact_chunk];if(!block.data)graph.allocate(block,contact_chunk);
            float weight=0.f;
            if(target_id!=UINT32_MAX) {
                const auto& a=graph.node(from_id).normal;const auto& b=graph.node(target_id).normal;
                weight=block_source_edge_weight(Vec3f(a[0],a[1],a[2]),Vec3f(b[0],b[1],b[2]));
            }
            graph.at(next)={target_id,target[0],t0,t1,draw[1],draw[2],draw[3],draw[4],weight};
            ++range.count;++graph.m_stats.contacts;
        }
    };
    void clear_storage()noexcept {
        m_ready=false;m_index.reset();m_sorted.reset();
        for(auto& block:m_nodes)block.reset();for(auto& block:m_contacts)block.reset();
        m_identity={};m_material=UINT32_MAX;m_original_boundaries=0;
        m_stats.cache_bytes=control_bytes();m_stats.nodes=m_stats.contacts=0;
        m_stats.max_physical_height=m_stats.max_logical_height=0;
    }
    Binding m_binding;uint64_t m_cap;SurfacePaintHostMemoryScope* m_scope;
    const uint32_t m_node_limit;
    Stats m_stats;SourceCacheIdentity m_identity{};uint32_t m_material=UINT32_MAX;
    size_t m_original_boundaries=0;bool m_ready=false;
    Block<uint32_t> m_index,m_sorted;
    std::array<Block<Node>,max_nodes/node_chunk> m_nodes;
    std::array<Block<Contact>,max_contacts/contact_chunk> m_contacts;
};
} // namespace Slic3r::GUI::PageFill::cpu_sparse
