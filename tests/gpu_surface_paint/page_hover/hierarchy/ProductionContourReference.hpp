#pragma once
// Diagnostic endpoint oracle. Candidate boundaries are inputs, never membership proof.
#include "CpuPageLargeOracleGeometry.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageReceipt.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuSparseCore.hpp"
#include <nlohmann/json.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <map>
#include <sstream>
#include <tuple>

namespace Slic3r::GUI::PageHoverTest::large_oracle {
namespace production_contour_detail {
// Root encoding and the streaming assembler can overlap, each capped at 2 MiB.
constexpr uint64_t controls_bytes=6ull<<20, scratch_bytes=6ull<<20, encoded_bytes=2ull<<20;
constexpr size_t patch_node_limit=contour_patch_node_limit, root_node_limit=patch_node_limit;
struct Controls {
    template<class F> static void independent(F&& action) {
        auto*& current=surface_paint_host_memory_scope();auto* saved=current;current=nullptr;
        try {action();current=saved;} catch(...) {current=saved;throw;}
    }
    Controls(){independent([]{surface_paint_host_memory().acquire(controls_bytes,SurfacePaintHostMemoryKind::Scratch);});}
    ~Controls(){independent([]{surface_paint_host_memory().release(controls_bytes,SurfacePaintHostMemoryKind::Scratch);});}
};
struct Selector final : TriangleSelector {
    struct VertexUV {uint32_t root;int64_t u,v;int vertex;};
    std::vector<VertexUV> uv;
    static uint64_t controls_required(size_t triangles,size_t vertices,size_t nodes) {
        return uint64_t(triangles)*sizeof(Triangle)+uint64_t(vertices)*sizeof(Vertex)+
            uint64_t(nodes)*(3u*sizeof(VertexUV)+sizeof(SurfacePaintCellKey)+3u*sizeof(uint32_t))+(1ull<<20);
    }
    Selector(const TriangleMesh& mesh,size_t triangles,size_t vertices)
        :TriangleSelector(mesh,std::make_shared<const std::vector<Vec3i32>>(its_face_neighbors(mesh.its)),
            std::make_shared<const std::vector<Vec3f>>(its_face_normals(mesh.its)),.6f,ImmutableGeometryTag{}) {
        reserve_isolated_geometry_storage(*this,triangles,vertices);
    }
    void index() {
        FillRegionGraph graph;graph.revision=fill_region_revision();graph.topology_revision=fill_region_topology_revision();
        graph.facets.reserve(m_triangles.size());
        for(size_t i=0;i<m_triangles.size();++i)if(m_triangles[i].valid()&&!m_triangles[i].is_split())graph.facets.push_back(int(i));
        std::vector<SurfacePaintCellKey> keys;
        demand(fill_region_cell_keys(graph,scratch_bytes,keys),"endpoint selector official leaf keys");
        uv.reserve(keys.size()*3u);
        for(size_t i=0;i<keys.size();++i) {
            SurfacePaintDyadicTriangle triangle;
            demand(surface_paint_cell_dyadic_triangle(keys[i],triangle),"endpoint selector official dyadic key");
            for(size_t j=0;j<3;++j)uv.push_back({keys[i].facet_id,
                int64_t(triangle.vertices[j].numerator[1])<<(31u-triangle.level),
                int64_t(triangle.vertices[j].numerator[2])<<(31u-triangle.level),m_triangles[graph.facets[i]].verts_idxs[j]});
        }
        std::sort(uv.begin(),uv.end(),[](const auto& a,const auto& b){return std::tie(a.root,a.u,a.v)<std::tie(b.root,b.u,b.v);});
        for(size_t i=1;i<uv.size();++i)if(std::tie(uv[i-1].root,uv[i-1].u,uv[i-1].v)==std::tie(uv[i].root,uv[i].u,uv[i].v))
            demand(m_vertices[uv[i-1].vertex].v==m_vertices[uv[i].vertex].v,"endpoint ambiguous selector vertex");
    }
    bool point(uint32_t root,const std::array<int64_t,2>& p,Vec3f& out)const {
        const auto key=std::make_tuple(root,p[0],p[1]);
        const auto it=std::lower_bound(uv.begin(),uv.end(),key,[](const auto& a,const auto& b){return std::tie(a.root,a.u,a.v)<b;});
        if(it==uv.end()||std::tie(it->root,it->u,it->v)!=key)return false;
        out=m_vertices.at(size_t(it->vertex)).v;return out.allFinite();
    }
    size_t triangle_capacity()const{return m_triangles.capacity();}
    size_t vertex_capacity()const{return m_vertices.capacity();}
};

class Patch {
public:
    Patch(const TriangleMesh& source,const SurfacePaintFacetTopology& topology,const GpuPaintCanonicalPageReceipt& receipt,
        uint32_t root,const std::function<void()>& check) : m_topology(topology),m_root(root) {
        m_roots.push_back(root);
        for(uint8_t edge=0;edge<3;++edge) {
            const auto* link=topology.edge(root,edge);
            if(link&&surface_paint_facet_edge_is_traversable(*link))m_roots.push_back(link->neighbor_facet);
        }
        std::sort(m_roots.begin(),m_roots.end());m_roots.erase(std::unique(m_roots.begin(),m_roots.end()),m_roots.end());
        std::map<int,int> vertices;
        for(const auto facet:m_roots) {
            demand(facet<source.its.indices.size(),"endpoint source root range");
            stl_triangle_vertex_indices local;
            for(size_t j=0;j<3;++j) {
                const int vertex=source.its.indices[facet][j];
                demand(vertex>=0&&size_t(vertex)<source.its.vertices.size(),"endpoint source vertex range");
                auto found=vertices.find(vertex);
                if(found==vertices.end()) {
                    const auto point=source.its.vertices[size_t(vertex)];demand(point.allFinite(),"endpoint source nonfinite");
                    const int index=int(m_mesh.its.vertices.size());m_mesh.its.vertices.push_back(point);
                    found=vertices.emplace(vertex,index).first;
                }
                local[j]=found->second;
            }
            m_mesh.its.indices.push_back(local);
        }
        SurfacePaintCompatibilityBudget budget;
        budget.max_materialized_facets=4;budget.max_nodes=patch_node_limit;budget.max_leaves=patch_node_limit;
        budget.max_leaf_edges=3u*patch_node_limit;budget.max_stitch_pairs=3u*patch_node_limit;
        budget.max_selector_nibbles=2u*patch_node_limit;budget.max_accounted_bytes=encoded_bytes;
        SurfacePaintCompatibilityBuildReport encoded_report;
        std::array<std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>,4> encoded_roots;
        std::array<uint64_t,4> canonical_nodes{1u,1u,1u,1u};
        demand(bool(receipt.archive()),"endpoint Page archive absent");
        for(size_t i=0;i<m_roots.size();++i) {
            const auto* current=receipt.archive()->root(m_roots[i]);
            if(current&&(current->node[1]&7u)==3u) {
                demand(current->logical_digest.valid(),"endpoint mixed root metadata invalid");
                canonical_nodes[i]=current->logical_digest.explicit_node_count;
            } else demand(!current||(current->node[1]&7u)==1u,"endpoint root metadata kind");
        }
        const size_t metadata_nodes=admit_contour_patch_nodes(canonical_nodes.data(),m_roots.size());
        size_t delivered=0,nodes=0;uint64_t retained_encoded=0;std::exception_ptr failure;
        GpuPaintRootFragmentPrewarmOptions options;options.resident_facets=m_roots.data();options.resident_facet_count=m_roots.size();
        options.max_metadata_visits=2u*m_roots.size()+1u;options.retain_folded_projection=false;
        options.current_root_metadata_consumer=[&](uint32_t facet,uint64_t count) {
            const auto found=std::lower_bound(m_roots.begin(),m_roots.end(),facet);
            demand(found!=m_roots.end()&&*found==facet,"endpoint foreign root metadata");
            demand(canonical_nodes[size_t(found-m_roots.begin())]==count,"endpoint root metadata changed");return true;
        };
        options.current_root_consumer=[&](const SurfacePaintHierarchySnapshot& current,uint32_t facet,bool resident) {
            try {
                check();const auto found=std::lower_bound(m_roots.begin(),m_roots.end(),facet);
                demand(resident&&found!=m_roots.end()&&*found==facet,"endpoint foreign current root");
                const size_t local=size_t(found-m_roots.begin());demand(!encoded_roots[local],"endpoint duplicate current root");
                SurfacePaintHierarchySnapshot remapped;remapped.default_state=current.default_state;remapped.nodes.reserve(current.nodes.size());
                for(auto node:current.nodes){node.key.facet_id=uint32_t(local);remapped.nodes.push_back(node);}
                nodes+=std::max(size_t(1),current.nodes.size());demand(nodes<=patch_node_limit,"endpoint patch node budget");
                std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
                demand(surface_paint_encode_compatibility_root(remapped,uint32_t(m_roots.size()),uint32_t(local),budget,
                    encoded,encoded_report)==SurfacePaintCompatibilityResult::Success&&encoded,"endpoint official root encoding");
                retained_encoded+=encoded->capacity_bytes();demand(retained_encoded<=encoded_bytes,"endpoint encoded root retention budget");
                encoded_roots[local]=std::move(encoded);
                ++delivered;return true;
            }catch(...){failure=std::current_exception();return false;}
        };
        GpuPaintRootFragmentWorkerOptions worker;worker.reader_cache_blocks=1;worker.root_limit=8;
        GpuPaintPageMaterializationReport report;
        const bool ready=receipt.prewarm_root_fragments_continuous(SIZE_MAX,nullptr,root_node_limit,worker,&report,nullptr,{},options);
        if(failure||!ready||delivered!=m_roots.size()||report.root_fragment_consumer_succeeded!=m_roots.size()||report.root_fragment_consumer_skipped) {
            // Optional prewarm can finish successfully after skipping a root.
            // Keep its actual refusal instead of turning it into a generic count error.
            nlohmann::json evidence{{"ready",ready},{"candidate_root",root},{"roots",m_roots},
                {"canonical_node_counts",std::vector<uint64_t>(canonical_nodes.begin(),canonical_nodes.begin()+m_roots.size())},
                {"requested",m_roots.size()},{"delivered",delivered},{"consumer_calls",report.root_fragment_consumer_calls},
                {"consumer_succeeded",report.root_fragment_consumer_succeeded},{"consumer_skipped",report.root_fragment_consumer_skipped},
                {"root_scratch_skipped",report.root_fragment_root_scratch_skipped},{"host_memory_skipped",report.root_fragment_host_memory_skipped},
                {"allocation_skipped",report.root_fragment_allocation_skipped},{"host_rejections",report.host_rejections},
                {"last_skipped_facet",report.root_fragment_last_skipped_facet},{"last_skipped_page",report.root_fragment_last_skipped_page},
                {"last_skipped_failure",static_cast<unsigned>(report.root_fragment_last_skipped_failure)},
                {"last_skipped_reason",gpu_paint_page_materialization_failure_name(report.root_fragment_last_skipped_failure)},
                {"failure",static_cast<unsigned>(report.failure)},{"detail",static_cast<unsigned>(report.detail)},
                {"failure_reason",gpu_paint_page_materialization_failure_name(report.failure)},
                {"stage",report.stage?report.stage:""},{"root_scratch_limit",root_node_limit},{"patch_node_limit",patch_node_limit},
                {"metadata_nodes",metadata_nodes},{"projected_nodes",nodes},
                {"resident_metadata_cursor",report.root_fragment_resident_metadata_cursor},{"resident_cursor",report.root_fragment_resident_cursor},
                {"reader_memory_denied_blocks",report.reader_memory_denied_blocks},{"reader_allocation_failed_blocks",report.reader_allocation_failed_blocks}};
            if(failure)try{std::rethrow_exception(failure);}catch(const std::exception& error){evidence["consumer_error"]=error.what();}
                catch(...){evidence["consumer_error"]="unknown";}
            throw std::runtime_error("endpoint CURRENT root inventory rejected: "+evidence.dump());
        }
        demand(nodes==metadata_nodes,"endpoint projected/metadata node count differs");
        std::unique_ptr<SurfacePaintCompatibilityEncodedAssembler> assembler;
        demand(SurfacePaintCompatibilityEncodedAssembler::begin(uint32_t(m_roots.size()),receipt.default_state(),budget,
            encoded_bytes,assembler,encoded_report)==SurfacePaintCompatibilityResult::Success,"endpoint encoder admission");
        for(size_t i=0;i<m_roots.size();++i) {
            check();demand(encoded_roots[i]&&assembler->append_encoded(*encoded_roots[i],encoded_report)==SurfacePaintCompatibilityResult::Success,
                "endpoint ordered root assembly");encoded_roots[i].reset();
        }
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
        demand(assembler->finish(encoded,encoded_report)==SurfacePaintCompatibilityResult::Success&&encoded&&encoded->valid(),"endpoint encoded receipt");
        assembler.reset();
        const size_t triangles=selector_triangle_capacity(nodes,m_roots.size(),size_t(encoded->selector_nibble_count()),encoded->data().triangles_to_split.size());
        const size_t vertex_count=m_mesh.its.vertices.size()+3u*((nodes-m_roots.size())/4u);
        demand(triangles<=2u*patch_node_limit&&vertex_count<=3u*patch_node_limit,"endpoint selector capacity budget");
        demand(Selector::controls_required(triangles,vertex_count,nodes)<=controls_bytes,"endpoint selector Host admission");
        m_selector=std::make_unique<Selector>(m_mesh,triangles,vertex_count);
        const auto triangle_capacity=m_selector->triangle_capacity(),vertex_capacity=m_selector->vertex_capacity();
        m_selector->deserialize(encoded->data(),true);encoded.reset();
        demand(m_selector->triangle_capacity()==triangle_capacity&&m_selector->vertex_capacity()==vertex_capacity,"endpoint selector unadmitted growth");
        m_selector->index();check();
    }
    Vec3f endpoint(const std::array<int64_t,2>& uv)const {
        Vec3f point;
        if(m_selector->point(local(m_root),uv,point))return point;
        for(uint8_t edge=0;edge<3;++edge) {
            int64_t t=0;const auto* link=m_topology.edge(m_root,edge);
            if(link&&surface_paint_facet_edge_is_traversable(*link)&&edge_parameter(edge,uv,t)&&
                m_selector->point(local(link->neighbor_facet),edge_uv(link->neighbor_edge,link->orientation_flip?denominator-t:t),point))return point;
        }
        throw std::runtime_error("candidate endpoint absent from exact selector own/neighbor vertices");
    }
private:
    uint32_t local(uint32_t root)const {
        const auto it=std::lower_bound(m_roots.begin(),m_roots.end(),root);
        demand(it!=m_roots.end()&&*it==root,"endpoint patch root absent");return uint32_t(it-m_roots.begin());
    }
    const SurfacePaintFacetTopology& m_topology;uint32_t m_root;
    std::vector<uint32_t> m_roots;TriangleMesh m_mesh;std::unique_ptr<Selector> m_selector;
};
}

inline nlohmann::json export_production_contour_reference(const TriangleMesh& mesh,const SurfacePaintFacetTopology& topology,
    const GpuPaintCanonicalPageReceipt& receipt,const PageFill::cpu_sparse::DrawEdge* edges,size_t count,
    const nlohmann::json& identity,const std::filesystem::path& output,const std::function<void()>& check_current) {
    using namespace production_contour_detail;
    demand(check_current&&receipt.valid()&&receipt.root_count()==mesh.its.indices.size()&&topology.facet_count()==mesh.its.indices.size(),"endpoint source identity");
    demand(edges&&count&&count<=(32ull<<20)/24u,"endpoint draw count budget");
    const uint32_t endian=1;demand(*reinterpret_cast<const uint8_t*>(&endian)==1,"endpoint export requires little endian");
    demand(output.is_absolute()&&output.u8string().size()<=4096&&!std::filesystem::exists(output),"endpoint output must be fresh/absolute");
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(120);
    const auto check=[&] {
        check_current();demand(std::chrono::steady_clock::now()<deadline,"endpoint export 120s deadline");
        const auto stats=surface_paint_host_memory().stats();const auto budget=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),stats.used_bytes);
        demand(budget.headroom_bytes>=(64ull<<20)&&stats.used_bytes<std::min(stats.limit_bytes,budget.limit_bytes),"endpoint export low Host memory");
    };
    check();Controls controls;SurfacePaintHostMemoryScope scope(scratch_bytes);
    demand(std::filesystem::create_directory(output),"endpoint output creation");
    const auto binary_path=output/"selector-endpoints.bin",uv_path=output/"candidate-boundary.jsonl",manifest_path=output/"manifest.json";
    std::ofstream binary(binary_path,std::ios::binary),uv_file(uv_path);
    std::array<uint64_t,12> header{0x00323346524f5043ull,1,96,72,uint64_t(count),identity.at("request").get<uint64_t>(),
        identity.at("parameter_generation").get<uint64_t>(),identity.at("source_mesh_revision").get<uint64_t>(),identity.at("source_commit_revision").get<uint64_t>(),0,0,0};
    binary.write(reinterpret_cast<const char*>(header.data()),sizeof(header));
    uint64_t uv_hash=14695981039346656037ull,float_hash=uv_hash,patches=0;uint32_t previous=UINT32_MAX;std::unique_ptr<Patch> patch;
    const auto hash=[](const void* data,size_t size,uint64_t& value){const auto* p=static_cast<const uint8_t*>(data);for(size_t i=0;i<size;++i)value=(value^p[i])*1099511628211ull;};
    size_t completed=0;
    try { for(size_t i=0;i<count;++i) {
        check();const auto& edge=edges[i];const auto segment=candidate_draw_segment(edge);
        demand(edge[0]<mesh.its.indices.size(),"endpoint candidate root range");
        if(previous!=edge[0]){patch.reset();patch=std::make_unique<Patch>(mesh,topology,receipt,edge[0],check);previous=edge[0];++patches;}
        const auto a=patch->endpoint({segment[1],segment[2]}),b=patch->endpoint({segment[3],segment[4]});
        const std::array<float,6> points{a.x(),a.y(),a.z(),b.x(),b.y(),b.z()};
        binary.write(reinterpret_cast<const char*>(segment.data()),48);binary.write(reinterpret_cast<const char*>(points.data()),24);
        uv_file<<nlohmann::json(segment).dump()<<'\n';hash(segment.data(),48,uv_hash);hash(points.data(),24,float_hash);
        completed=i+1u;
    }} catch(const std::exception& error) {
        binary.flush();uv_file.flush();
        const nlohmann::json failure{{"schema","gpu_fill_candidate_endpoint_failure_v1"},{"complete",false},
            {"request",identity.at("request")},{"completed_edges",completed},{"expected_edges",count},
            {"failed_candidate_root",completed<count?edges[completed][0]:UINT32_MAX},{"error",error.what()},
            {"host_limit_bytes",controls_bytes+scratch_bytes+2u*encoded_bytes},{"scratch_peak_bytes",scope.peak_bytes},
            {"candidate_boundary_consumed",true},{"independent_membership",false},{"acceptance_complete",false}};
        std::ofstream failed(output/"failure.json");failed<<failure.dump(2);failed.flush();throw;
    }
    patch.reset();header[9]=uv_hash;header[10]=float_hash;binary.seekp(0);binary.write(reinterpret_cast<const char*>(header.data()),sizeof(header));
    binary.flush();uv_file.flush();demand(bool(binary)&&bool(uv_file),"endpoint export write");check();
    const auto hex=[](uint64_t value){std::ostringstream out;out<<std::hex<<std::setfill('0')<<std::setw(16)<<value;return out.str();};
    nlohmann::json result{{"schema","gpu_fill_candidate_boundary_selector_f32_v1"},{"identity",identity},{"count",count},
        {"root_count",mesh.its.indices.size()},{"production_selector_oracle",false},{"candidate_members_consumed",false},
        {"candidate_boundary_consumed",true},{"independent_membership",false},{"float_source","production_selector_vertices"},
        {"root_uv_fnv",hex(uv_hash)},{"float_fnv",hex(float_hash)},{"binary_path",binary_path.u8string()},{"root_uv_path",uv_path.u8string()},
        {"manifest_path",manifest_path.u8string()},{"host_limit_bytes",controls_bytes+scratch_bytes+2u*encoded_bytes},
        {"scratch_peak_bytes",scope.peak_bytes},{"patch_count",patches},{"maximum_patch_nodes",patch_node_limit},
        {"projection_cache_retained",false},{"reader_cache_blocks",1},{"full_float_arrays",false},{"acceptance_complete",false}};
    demand(scope.valid,"endpoint scratch ownership");std::ofstream manifest(manifest_path);manifest<<result.dump(2);manifest.flush();
    demand(bool(manifest),"endpoint manifest write");return result;
}
}
