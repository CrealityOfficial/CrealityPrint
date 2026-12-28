#pragma once
// Test-only, post-endpoint production selector over an independently closed crop.
#include "CpuPageLargeOracleGeometry.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageReceipt.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalRootProjectionCache.hpp"
#include <nlohmann/json.hpp>
#include <chrono>
#include <functional>
#include <istream>
#include <ostream>
#include <iomanip>
#include <sstream>
#include <map>
#include <memory>
#include <set>
#include <string>

namespace Slic3r::GUI::PageHoverTest::large_oracle {
class CpuPageLargeOracle final {
public:
    using Key=std::array<uint32_t,4>;
    struct Answer {std::vector<Key> members;std::vector<Segment> boundaries;};
    static constexpr uint64_t host_limit_bytes=128ull<<20;
    static constexpr uint64_t control_bytes=112ull<<20;
    static constexpr uint64_t tracked_scratch_bytes=host_limit_bytes-control_bytes;
    static constexpr uint64_t minimum_host_headroom_bytes=32ull<<20;
    static constexpr uint64_t float_export_control_allowance_bytes=65536;
    CpuPageLargeOracle(std::shared_ptr<const TriangleMesh> mesh,
        std::shared_ptr<const SurfacePaintFacetTopology> topology,
        std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
        std::istream& members,std::istream& boundary,std::function<void()> check,const std::atomic<bool>* cancelled=nullptr)
        :m_mesh(std::move(mesh)),m_topology(std::move(topology)),m_receipt(std::move(receipt)),m_check(std::move(check)),m_cancelled(cancelled) {
        demand(m_mesh&&m_topology&&m_receipt&&m_receipt->valid(),"large oracle source absent");
        demand(m_mesh->its.indices.size()==m_topology->facet_count(),"large oracle topology mismatch");
        reset_deadline();checkpoint();
        m_controls=std::make_unique<Controls>();
        read_records(members,m_golden,137147u);read_records(boundary,m_golden_boundary,47870u);
        std::sort(m_golden.begin(),m_golden.end());std::sort(m_golden_boundary.begin(),m_golden_boundary.end());
        demand(std::adjacent_find(m_golden.begin(),m_golden.end())==m_golden.end(),"large oracle duplicate golden member");
        for(const auto& key:m_golden) {
            demand(key[0]<m_mesh->its.indices.size()&&key[3]<=kSurfacePaintMaxLevel,"large oracle golden root/depth range");
            const SurfacePaintCellKey logical{key[0],uint16_t(key[3]),uint64_t(key[1])|(uint64_t(key[2])<<32u)};
            demand(surface_paint_cell_key_is_valid(logical),"large oracle malformed golden key");m_component.insert(key[0]);
        }
        m_roots.assign(m_component.begin(),m_component.end());
        for(const auto root:m_component)for(uint8_t edge=0;edge<3;++edge) {
            const auto* link=m_topology->edge(root,edge);demand(link!=nullptr,"large oracle missing topology edge");
            if(surface_paint_facet_edge_is_traversable(*link))m_roots.push_back(link->neighbor_facet);
            else demand(surface_paint_facet_edge_has_flag(*link,PaintFacetEdgeFlag::Boundary),"large oracle exceptional source topology");
        }
        std::sort(m_roots.begin(),m_roots.end());m_roots.erase(std::unique(m_roots.begin(),m_roots.end()),m_roots.end());
        demand(m_roots.size()<=220000u,"large oracle crop root cap");
        m_evidence={{"component_roots",m_component.size()},{"crop_roots",m_roots.size()},{"crop_root_count",m_roots.size()},
            {"pinned_member_count",m_golden.size()},{"pinned_boundary_count",m_golden_boundary.size()},
            {"host_limit_bytes",host_limit_bytes},{"control_reservation_bytes",control_bytes},
            {"deadline_seconds",120},{"deadline_enforcement","cooperative bounded production units; owned-process watchdog required"},
            {"tracked_scratch_peak_bytes",0},{"host_peak_bytes",control_bytes},{"projection_cache_global_bytes",0},
            {"baseline_closure_verified",false}};
    }
    CpuPageLargeOracle(const CpuPageLargeOracle&)=delete;
    CpuPageLargeOracle& operator=(const CpuPageLargeOracle&)=delete;
    void prepare(const Vec3f& hit,uint32_t global_root=1141818u,uint32_t material=4u) {
        demand(!m_selector,"large oracle already prepared");
        SurfacePaintHostMemoryScope scope(tracked_scratch_bytes);ScopeEvidence recorded{m_evidence,scope};checkpoint();
        m_material=material;build_mesh();build_encoding();
        const size_t nodes=size_t(m_node_count),splits=(nodes-m_roots.size())/4u;
        const size_t vertices=m_local_mesh.its.vertices.size()+3u*splits;
        const size_t triangle_capacity=selector_triangle_capacity(nodes,m_roots.size(),size_t(m_encoded->selector_nibble_count()),
            m_encoded->data().triangles_to_split.size());
        // The reservation covers every untracked STL capacity, selector scratch,
        // result and symbolic map, plus the separately charged encoded backing.
        const uint64_t metadata=uint64_t(m_roots.size())*80u+uint64_t(m_golden.capacity())*sizeof(Key)+
            uint64_t(m_golden_boundary.capacity())*sizeof(NormalizedSegment)+
            uint64_t(m_local_mesh.its.vertices.capacity())*sizeof(Vec3f)+
            uint64_t(m_local_mesh.its.indices.capacity())*sizeof(stl_triangle_vertex_indices)+(2ull<<20)+float_export_control_allowance_bytes;
        const uint64_t selector=uint64_t(triangle_capacity)*36u+uint64_t(vertices)*16u+uint64_t(m_roots.size())*24u;
        const uint64_t index=uint64_t(nodes)*4u+uint64_t(m_leaf_count)*116u;
        const uint64_t query=uint64_t(nodes)*25u+uint64_t(m_leaf_count)*72u+uint64_t(m_golden.size())*128u;
        const uint64_t planned=GpuPaintCanonicalRootProjectionCache::budget_bytes+metadata+selector+
            std::max({24ull<<20,index,query});
        m_evidence["decoded_nodes"]=nodes;m_evidence["maximum_decoded_vertices"]=vertices;
        m_evidence["required_control_bytes"]=planned;
        demand(planned<=control_bytes,"large oracle decoded partition exceeds 112MiB controls within 128MiB hard limit");
        m_selector=std::make_unique<Selector>(m_local_mesh,triangle_capacity,vertices);
        const auto triangle_capacity_before=m_selector->triangle_capacity();
        m_evidence["selector_triangle_capacity_before_decode"]=triangle_capacity_before;
        m_selector->deserialize(m_encoded->data(),true);m_encoded.reset();checkpoint();
        m_evidence["selector_triangle_capacity_after_decode"]=m_selector->triangle_capacity();
        demand(m_selector->triangle_capacity()==triangle_capacity_before,"large oracle selector triangle capacity grew beyond admission");
        for(const auto global:m_component) {
            const auto local=local_root(global);const auto& actual=m_selector->get_neighbors().at(local);
            for(uint8_t edge=0;edge<3;++edge) {
                const auto* link=m_topology->edge(global,edge);
                const int expected=surface_paint_facet_edge_is_traversable(*link)?int(local_root(link->neighbor_facet)):-1;
                demand(actual[edge]==expected,"large oracle cropped selector/source topology disagreement");
            }
        }
        m_selector->index_vertices();
        const auto baseline=answer(hit,global_root,-1.f,TriangleSelector::ClippingPlane{});
        demand(baseline.members==m_golden,"large oracle unrestricted complete membership closure differs");
        demand(normalize_segments(baseline.boundaries)==m_golden_boundary,"large oracle unrestricted complete normalized boundary differs");
        for(const auto& member:baseline.members)demand(m_component.count(member[0])!=0,"large oracle same-color selection escaped independent component");
        m_material=material;m_closed=true;m_evidence["baseline_closure_verified"]=true;
        m_evidence["compatible_leaf_count"]=m_selector->leaf_count();
        m_evidence["tracked_scratch_peak_bytes"]=scope.peak_bytes;
        m_evidence["host_peak_bytes"]=control_bytes+scope.peak_bytes;
        m_evidence["projection_cache_global_bytes"]=GpuPaintCanonicalRootProjectionCache::globally_retained_bytes();
        demand(scope.valid,"large oracle scratch ownership");scope.close();
    }
    Answer select(const Vec3f& hit,uint32_t global_root,float angle,const TriangleSelector::ClippingPlane& clip) {
        demand(m_closed&&m_selector,"large oracle unqualified crop");
        demand(m_component.count(global_root)!=0,"large oracle seed outside independently closed component");
        if(!m_first_select)reset_deadline();m_first_select=false;
        SurfacePaintHostMemoryScope scope(tracked_scratch_bytes);ScopeEvidence recorded{m_evidence,scope};
        m_float_export_ready=false;auto result=answer(hit,global_root,angle,clip);
        for(const auto& key:result.members)demand(std::binary_search(m_golden.begin(),m_golden.end(),key),"large oracle predicate escaped pinned partition");
        checkpoint();demand(scope.valid,"large oracle predicate scratch ownership");scope.close();m_float_export_ready=true;return result;
    }
    // Stream the ACTUAL recursively rounded production-selector vertices. No
    // full float-boundary vector or candidate DrawEdges is materialized.
    nlohmann::json export_float_boundaries(const Answer& selected,std::ostream& output,const nlohmann::json& identity) {
        demand(m_float_export_ready&&m_selector,"large oracle float export requires fresh select");
        m_float_export_ready=false;checkpoint();
        const uint32_t endian=1;demand(*reinterpret_cast<const uint8_t*>(&endian)==1,"large oracle binary requires little endian");
        std::array<uint64_t,12> header{0x00323346524f5043ull,1,96,72,uint64_t(selected.boundaries.size()),
            identity.at("request").get<uint64_t>(),identity.at("parameter_generation").get<uint64_t>(),
            identity.at("source_mesh_revision").get<uint64_t>(),identity.at("source_commit_revision").get<uint64_t>(),0,0,0};
        demand(header[4]>0&&header[4]<=(32ull<<20)/24u,"large oracle float export GPU bound");
        output.write(reinterpret_cast<const char*>(header.data()),sizeof(header));
        uint64_t uv_hash=14695981039346656037ull,float_hash=uv_hash;size_t row=0;
        const auto hash=[](const void* data,size_t bytes,uint64_t& value) {
            const auto* p=static_cast<const uint8_t*>(data);for(size_t i=0;i<bytes;++i)value=(value^p[i])*1099511628211ull;
        };
        std::vector<Vec2i32> edges;
        for(uint32_t root=0;root<m_roots.size();++root) {
            if((root&255u)==0)checkpoint();edges.clear();m_selector->get_seed_fill_contour_for_facet(int(root),edges);
            for(const auto& edge:edges) {
                const auto symbolic=boundary_segment(root,edge);
                demand(row<selected.boundaries.size()&&symbolic==selected.boundaries[row],"large oracle float/rootUV sequence changed");
                const auto a=m_selector->point(edge[0]),b=m_selector->point(edge[1]);
                demand(a.allFinite()&&b.allFinite(),"large oracle float endpoint nonfinite");
                const std::array<float,6> points{a.x(),a.y(),a.z(),b.x(),b.y(),b.z()};
                output.write(reinterpret_cast<const char*>(symbolic.data()),48);output.write(reinterpret_cast<const char*>(points.data()),24);
                hash(symbolic.data(),48,uv_hash);hash(points.data(),24,float_hash);++row;
            }
        }
        demand(row==selected.boundaries.size(),"large oracle float export incomplete");
        header[9]=uv_hash;header[10]=float_hash;output.seekp(0);output.write(reinterpret_cast<const char*>(header.data()),sizeof(header));output.flush();
        demand(bool(output),"large oracle float export write failed");checkpoint();
        const auto hex=[](uint64_t value){std::ostringstream s;s<<std::hex<<std::setfill('0')<<std::setw(16)<<value;return s.str();};
        m_evidence["float_export_extra_full_arrays"]=false;m_evidence["float_export_record_bytes"]=72;
        m_evidence["float_export_workspace"]="existing admitted one-root contour vector plus fixed-size header/record; no full float arrays";
        m_evidence["float_export_additional_control_allowance_bytes"]=float_export_control_allowance_bytes;
        return {{"schema","gpu_fill_production_selector_boundary_f32_v1"},{"identity",identity},{"count",row},
            {"production_selector_oracle",true},{"candidate_members_consumed",false},
            {"float_source","production_selector_vertices"},{"root_uv_fnv",hex(uv_hash)},{"float_fnv",hex(float_hash)}};
    }
    nlohmann::json evidence() const {return m_evidence;}
private:
    struct ScopeEvidence {
        nlohmann::json& evidence;SurfacePaintHostMemoryScope& scope;
        ~ScopeEvidence(){evidence["tracked_scratch_peak_bytes"]=std::max(evidence["tracked_scratch_peak_bytes"].get<uint64_t>(),scope.peak_bytes);
            evidence["host_peak_bytes"]=std::max(evidence["host_peak_bytes"].get<uint64_t>(),control_bytes+scope.peak_bytes);
            evidence["projection_cache_global_bytes"]=GpuPaintCanonicalRootProjectionCache::globally_retained_bytes();}
    };
    struct Controls {
        Controls(){independent([]{surface_paint_host_memory().acquire(control_bytes,SurfacePaintHostMemoryKind::Scratch);});}
        ~Controls(){independent([]{surface_paint_host_memory().release(control_bytes,SurfacePaintHostMemoryKind::Scratch);});}
        template<class F> static void independent(F&& action) {
            auto*& current=surface_paint_host_memory_scope();auto* old=current;current=nullptr;
            try{action();current=old;}catch(...){current=old;throw;}
        }
    };
    struct VertexUV {uint32_t root;int vertex;int64_t u,v;
        bool operator<(const VertexUV& other)const{return std::tie(root,vertex)<std::tie(other.root,other.vertex);}};
    struct Selector final:TriangleSelector {
        std::vector<VertexUV> uv;
        Selector(const TriangleMesh& mesh,size_t nodes,size_t vertices)
            :TriangleSelector(mesh,std::make_shared<const std::vector<Vec3i32>>(its_face_neighbors(mesh.its)),
                std::make_shared<const std::vector<Vec3f>>(its_face_normals(mesh.its)),.6f,ImmutableGeometryTag{}) {
            reserve_isolated_geometry_storage(*this,nodes,vertices);
        }
        size_t leaf_count() const {return size_t(std::count_if(m_triangles.begin(),m_triangles.end(),[](const auto& t){return t.valid()&&!t.is_split();}));}
        size_t triangle_capacity()const{return m_triangles.capacity();}
        Vec3f point(int index)const{return m_vertices.at(size_t(index)).v;}
        void index_vertices() {
            FillRegionGraph graph;graph.revision=fill_region_revision();graph.topology_revision=fill_region_topology_revision();
            graph.facets.reserve(leaf_count());
            for(size_t i=0;i<m_triangles.size();++i)if(m_triangles[i].valid()&&!m_triangles[i].is_split())graph.facets.push_back(int(i));
            std::vector<SurfacePaintCellKey> keys;
            demand(fill_region_cell_keys(graph,tracked_scratch_bytes,keys),"large oracle official leaf keys failed");
            uv.reserve(3u*keys.size());
            for(size_t i=0;i<keys.size();++i) {
                SurfacePaintDyadicTriangle triangle;demand(surface_paint_cell_dyadic_triangle(keys[i],triangle),"large oracle official dyadic geometry failed");
                const auto& leaf=m_triangles[graph.facets[i]];
                for(size_t j=0;j<3u;++j)uv.push_back({keys[i].facet_id,leaf.verts_idxs[j],
                    int64_t(triangle.vertices[j].numerator[1])<<(31u-triangle.level),
                    int64_t(triangle.vertices[j].numerator[2])<<(31u-triangle.level)});
            }
            std::sort(uv.begin(),uv.end());
            for(size_t i=1;i<uv.size();++i)if(!(uv[i-1]<uv[i]))
                demand(uv[i-1].u==uv[i].u&&uv[i-1].v==uv[i].v,"large oracle inconsistent actual vertex UV");
            uv.erase(std::unique(uv.begin(),uv.end(),[](const auto& a,const auto& b){return !(a<b)&&!(b<a);}),uv.end());
        }
        bool lookup(uint32_t root,int vertex,std::array<int64_t,2>& result)const {
            const VertexUV key{root,vertex,0,0};const auto it=std::lower_bound(uv.begin(),uv.end(),key);
            if(it==uv.end()||it->root!=root||it->vertex!=vertex)return false;result={it->u,it->v};return true;
        }
        std::vector<Key> selected(const std::vector<uint32_t>& roots,uint32_t material)const {
            FillRegionGraph graph;graph.revision=fill_region_revision();graph.topology_revision=fill_region_topology_revision();
            for(size_t i=0;i<m_triangles.size();++i)if(m_triangles[i].valid()&&!m_triangles[i].is_split()&&m_triangles[i].is_selected_by_seed_fill()) {
                demand(uint32_t(m_triangles[i].get_state())==material,"large oracle seed material mismatch");graph.facets.push_back(int(i));}
            std::vector<SurfacePaintCellKey> values;
            demand(fill_region_cell_keys(graph,tracked_scratch_bytes,values),"large oracle selected official keys failed");
            std::vector<Key> result;result.reserve(values.size());
            for(const auto& key:values)result.push_back({roots.at(key.facet_id),uint32_t(key.child_path),uint32_t(key.child_path>>32u),key.level});
            std::sort(result.begin(),result.end());return result;
        }
    };
    template<class T> void read_records(std::istream& stream,std::vector<T>& output,size_t cap) {
        output.reserve(cap);std::string line;
        while(std::getline(stream,line)) {checkpoint();demand(line.size()<1024&&output.size()<cap,"large oracle pinned input cap");
            output.push_back(nlohmann::json::parse(line).template get<T>());}
        demand(stream.eof(),"large oracle incomplete pinned input");
    }
    void reset_deadline(){m_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(120);}
    void checkpoint()const {
        demand(!m_cancelled||!m_cancelled->load(std::memory_order_relaxed),"large oracle cancelled");
        if(m_check)m_check();demand(std::chrono::steady_clock::now()<m_deadline,"large oracle 120s deadline");
        const auto stats=surface_paint_host_memory().stats();
        const auto policy=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),stats.used_bytes);
        demand(policy.headroom_bytes>=minimum_host_headroom_bytes,"large oracle low Host memory");
    }
    uint32_t local_root(uint32_t global)const {
        const auto it=std::lower_bound(m_roots.begin(),m_roots.end(),global);
        demand(it!=m_roots.end()&&*it==global,"large oracle root outside crop");return uint32_t(it-m_roots.begin());
    }
    void build_mesh() {
        std::map<int,int> vertices;m_local_mesh.its.indices.reserve(m_roots.size());
        for(const auto root:m_roots) {
            checkpoint();stl_triangle_vertex_indices local;
            const auto& source=m_mesh->its.indices.at(root);
            for(size_t j=0;j<3u;++j) {
                const int original=source[j];demand(original>=0&&size_t(original)<m_mesh->its.vertices.size(),"large oracle source vertex range");
                auto found=vertices.find(original);
                if(found==vertices.end()) {
                    const auto& point=m_mesh->its.vertices[size_t(original)];demand(point.allFinite(),"large oracle nonfinite source vertex");
                    const int index=int(m_local_mesh.its.vertices.size());m_local_mesh.its.vertices.push_back(point);
                    found=vertices.emplace(original,index).first;
                }
                local[j]=found->second;
            }
            m_local_mesh.its.indices.push_back(local);
        }
    }
    void build_encoding() {
        SurfacePaintCompatibilityBudget budget;
        budget.max_materialized_facets=m_roots.size();budget.max_nodes=600000u;budget.max_leaves=450000u;
        budget.max_leaf_edges=1350000u;budget.max_stitch_pairs=1350000u;
        budget.max_selector_nibbles=1200000u;budget.max_accounted_bytes=control_bytes;
        std::unique_ptr<SurfacePaintCompatibilityEncodedAssembler> assembler;SurfacePaintCompatibilityBuildReport encoded_report;
        demand(SurfacePaintCompatibilityEncodedAssembler::begin(uint32_t(m_roots.size()),SurfacePaintState::Unpainted,
            budget,16ull<<20,assembler,encoded_report,m_cancelled)==SurfacePaintCompatibilityResult::Success,"large oracle encoded assembler admission");
        for(size_t offset=0;offset<m_roots.size();offset+=4096u) {
            checkpoint();const size_t count=std::min(size_t(4096),m_roots.size()-offset);size_t delivered=0;
            std::vector<std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>> batch(count);
            uint64_t batch_bytes=0;
            std::exception_ptr failure;
            GpuPaintRootFragmentPrewarmOptions options;options.resident_facets=m_roots.data()+offset;
            options.resident_facet_count=count;options.max_metadata_visits=2u*count+1u;
            options.current_root_consumer=[&](const SurfacePaintHierarchySnapshot& current,uint32_t facet,bool resident) {
                try {
                    checkpoint();demand(resident,"large oracle projected nonresident root");
                    const auto begin=m_roots.begin()+offset,end=begin+count;
                    const auto found=std::lower_bound(begin,end,facet);
                    demand(found!=end&&*found==facet,"large oracle foreign projected root");
                    const size_t index=size_t(found-begin);demand(!batch[index],"large oracle duplicate projected root");
                    SurfacePaintHierarchySnapshot remapped;remapped.default_state=current.default_state;
                    const uint32_t local=uint32_t(offset+index);remapped.nodes.reserve(current.nodes.size());
                    for(auto node:current.nodes){node.key.facet_id=local;remapped.nodes.push_back(node);}
                    m_node_count+=remapped.nodes.empty()?1u:remapped.nodes.size();
                    m_leaf_count+=remapped.nodes.empty()?1u:size_t(std::count_if(remapped.nodes.begin(),remapped.nodes.end(),
                        [](const auto& node){return node.kind==SurfacePaintHierarchyNodeKind::Uniform;}));
                    m_evidence["projected_nodes"]=m_node_count;m_evidence["projected_leaves"]=m_leaf_count;
                    m_evidence["projected_roots"]=offset+delivered+1u;
                    demand(m_node_count<=600000u,"large oracle current crop partition exceeds 600000 decoded nodes");
                    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
                    demand(surface_paint_encode_compatibility_root(remapped,uint32_t(m_roots.size()),local,budget,encoded,encoded_report,m_cancelled)==
                        SurfacePaintCompatibilityResult::Success&&encoded,"large oracle production root encoding failed");
                    batch_bytes+=encoded->capacity_bytes();demand(batch_bytes<=(8ull<<20),"large oracle encoded batch exceeds 8MiB allowance");
                    batch[index]=std::move(encoded);
                    ++delivered;return true;
                }catch(...){failure=std::current_exception();return false;}
            };
            GpuPaintPageMaterializationReport projected;
            const bool ready=m_receipt->prewarm_root_fragments(SIZE_MAX,2u*count,m_cancelled,262144u,&projected,nullptr,{},options);
            if(failure)std::rethrow_exception(failure);
            demand(ready,"large oracle CURRENT root projection failed");
            require_callback_inventory(count,delivered,projected.root_fragment_consumer_succeeded,projected.root_fragment_consumer_skipped);
            for(const auto& encoded:batch) {
                checkpoint();demand(bool(encoded),"large oracle missing projected root payload");
                demand(assembler->append_encoded(*encoded,encoded_report,m_cancelled)==SurfacePaintCompatibilityResult::Success,"large oracle append complete root failed");
            }
        }
        demand(assembler->finish(m_encoded,encoded_report,m_cancelled)==SurfacePaintCompatibilityResult::Success&&m_encoded&&m_encoded->valid(),
            "large oracle complete production encoding failed");
    }
    std::array<int64_t,2> vertex_uv(uint32_t local,int vertex)const {
        std::array<int64_t,2> uv;if(m_selector->lookup(local,vertex,uv))return uv;
        const uint32_t global=m_roots.at(local);
        for(uint8_t edge=0;edge<3;++edge) {
            const auto* link=m_topology->edge(global,edge);
            if(!link||!surface_paint_facet_edge_is_traversable(*link))continue;
            const auto it=std::lower_bound(m_roots.begin(),m_roots.end(),link->neighbor_facet);
            if(it==m_roots.end()||*it!=link->neighbor_facet)continue;
            std::array<int64_t,2> neighbor;int64_t t;
            if(m_selector->lookup(uint32_t(it-m_roots.begin()),vertex,neighbor)&&edge_parameter(link->neighbor_edge,neighbor,t))
                return edge_uv(edge,link->orientation_flip?denominator-t:t);
        }
        throw std::runtime_error("large oracle contour vertex has no exact own/neighbor UV");
    }
    Answer answer(const Vec3f& hit,uint32_t global,float angle,const TriangleSelector::ClippingPlane& clip) {
        checkpoint();const uint32_t local=local_root(global);
        m_selector->bucket_fill_select_triangles(hit,int(local),clip,angle,true,true);checkpoint();
        Answer result;result.members=m_selector->selected(m_roots,m_material);
        std::vector<Vec2i32> edges;
        for(uint32_t root=0;root<m_roots.size();++root) {
            if((root&255u)==0)checkpoint();edges.clear();m_selector->get_seed_fill_contour_for_facet(int(root),edges);
            for(const auto& edge:edges) {
                result.boundaries.push_back(boundary_segment(root,edge));
            }
        }
        checkpoint();return result;
    }
    Segment boundary_segment(uint32_t root,const Vec2i32& edge)const {
        const auto a=vertex_uv(root,edge[0]),b=vertex_uv(root,edge[1]);int64_t other=m_roots[root];
        for(uint8_t side=0;side<3;++side) {
            int64_t ta,tb;if(!edge_parameter(side,a,ta)||!edge_parameter(side,b,tb))continue;
            const auto* link=m_topology->edge(m_roots[root],side);
            demand(link&&surface_paint_facet_edge_is_traversable(*link),"large oracle contour on open/exceptional source edge");
            other=link->neighbor_facet;break;
        }
        return {int64_t(m_roots[root]),a[0],a[1],b[0],b[1],other};
    }
    std::shared_ptr<const TriangleMesh> m_mesh;
    std::shared_ptr<const SurfacePaintFacetTopology> m_topology;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> m_receipt;
    std::function<void()> m_check;const std::atomic<bool>* m_cancelled=nullptr;std::chrono::steady_clock::time_point m_deadline;
    std::unique_ptr<Controls> m_controls;
    std::vector<Key> m_golden;std::vector<NormalizedSegment> m_golden_boundary;
    std::set<uint32_t> m_component;std::vector<uint32_t> m_roots;
    TriangleMesh m_local_mesh;std::unique_ptr<Selector> m_selector;
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> m_encoded;
    uint64_t m_node_count=0,m_leaf_count=0;uint32_t m_material=4;bool m_closed=false,m_first_select=true,m_float_export_ready=false;nlohmann::json m_evidence;
};
}
