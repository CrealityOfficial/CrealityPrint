#pragma once
#include "slic3r/GUI/GpuSurfacePaint/Fill/DirectPageArchiveQuery.hpp"
#include <iostream>

namespace direct_page_archive_regression {
using namespace Slic3r;
using namespace Slic3r::GUI;
namespace direct = PageFill::cpu_sparse::direct;
inline void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
inline GpuPaintArchiveNode leaf(uint32_t state) { return {state,1u,UINT32_MAX,0u}; }
inline GpuPaintArchiveNode mixed(uint32_t slot) { return {255u,3u,slot,7u}; }
inline GpuPaintArchivePage payload(uint32_t state)
{
    GpuPaintArchivePage page{};
    for(uint32_t c=0;c<4;++c) { const auto n=leaf(state+c);std::copy(n.begin(),n.end(),page.begin()+4*c); }
    page[16]=UINT32_MAX;page[17]=7;page[18]=3;return page;
}
// Exercise the production snapshot decoder with owned immutable test archives.
// GUI tests separately verify production owner/history invalidation.
struct CheckInput final: direct::Input {
    direct::RootInfo describe(uint32_t) override {return {};}
    PageFill::cpu_sparse::Link neighbor(uint32_t,uint32_t) override {return {};}
    bool cross(uint32_t,uint32_t) override {return true;}
    void decode(uint32_t,direct::Row*,uint32_t,uint32_t,const std::atomic<bool>&,direct::SharedLedger&) const override {}
    void check() override {PageFill::page_host_memory_checkpoint();}
};
inline void decoded(const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    const std::array<uint32_t,4>& expected)
{
    PageFill::PageRegionSource source;
    source.baseline.archive=archive;
    source.geometry=std::make_shared<TriangleMesh>();
    PageFill::DirectPageArchiveQuery input(source,-1.f,{},false);
    const auto info=input.describe(0);
    require(info.token==direct::branch && info.groups==1,"current Page census");
    direct::Row actual{};std::atomic<bool> cancelled{false};
    CheckInput check;direct::SharedLedger ledger(check);
    input.decode(0,&actual,1,0,cancelled,ledger);
    require(actual==expected,"direct preview used stale Page colors");
}
template<class F> inline void rejects(F action,const char* why) {
    bool rejected=false;try{action();}catch(const std::exception&){rejected=true;}require(rejected,why);
}
struct QueryInput final:direct::Input {
    PageFill::PageRegionSource source;
    std::optional<PageFill::DirectPageArchiveQuery> adapter;
    QueryInput(const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive) {
        auto mesh=std::make_shared<TriangleMesh>();
        mesh->its.vertices={{0,0,0},{1,0,0},{0,1,0},{1,1,0}};
        mesh->its.indices={{0,1,2},{1,3,2}};
        auto topology=std::make_shared<SurfacePaintFacetTopology>();PaintTopologyBuildReport report;
        require(surface_paint_build_facet_topology(mesh->its,*topology,report)==PaintTopologyBuildResult::Success,"direct seam topology");
        source.geometry=mesh;source.topology=topology;source.baseline.archive=archive;
        adapter.emplace(source,-1.f,std::array<float,4>{},false);
    }
    direct::RootInfo describe(uint32_t f)override{return adapter->describe(f);}
    PageFill::cpu_sparse::Link neighbor(uint32_t f,uint32_t e)override{return adapter->neighbor(f,e);}
    bool cross(uint32_t a,uint32_t b)override{return adapter->cross(a,b);}
    void decode(uint32_t f,direct::Row* p,uint32_t n,uint32_t b,const std::atomic<bool>& c,direct::SharedLedger& l)const override {adapter->decode(f,p,n,b,c,l);}
    void check()override{PageFill::page_host_memory_checkpoint();}
};
inline void trees_and_protections()
{
    SurfacePaintHierarchySnapshot snapshot;
    std::vector<SurfacePaintHierarchyNodeSnapshot> hierarchy;
    const auto tree=[&](auto&& self,SurfacePaintCellKey key,unsigned depth)->void {
        hierarchy.push_back({key,depth?SurfacePaintHierarchyNodeKind::Mixed:SurfacePaintHierarchyNodeKind::Uniform,
            depth?SurfacePaintState::Invalid:SurfacePaintState(((key.child_path >> (2u*(key.level-1u))) & 3u) == 3u ? 2u : 1u)});
        if(depth)for(uint32_t c=0;c<4;++c){SurfacePaintCellKey child;
            require(surface_paint_child_cell_key(key,SurfacePaintChild(c),child),"direct child key");self(self,child,depth-1);}
    };
    tree(tree,{0,0,0},7);tree(tree,{1,0,0},5);
    std::sort(hierarchy.begin(),hierarchy.end(),[](const auto& a,const auto& b){return a.key<b.key;});
    snapshot.nodes.assign(hierarchy.begin(),hierarchy.end());
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot,receipt),"nested direct receipt");
    const auto canonical=CanonicalPageSource::create(receipt,2u,17u);
    require(bool(canonical),"nested canonical");
    SurfacePaintHostVector<GpuPaintArchivePage,SurfacePaintHostMemoryKind::Archive> pages;
    const auto page_count=std::count_if(hierarchy.begin(),hierarchy.end(),[](const auto& n){return n.kind==SurfacePaintHierarchyNodeKind::Mixed;});
    GpuPaintArchiveReadCursor reference_reader(*canonical);
    for(uint32_t i=0;i<page_count;++i){GpuPaintArchivePage page;
        require(reference_reader.read_page(17+i,page),"nested canonical source read");
        page[17]=7;for(uint32_t c=0;c<4;++c)if((page[4*c+1]&7u)==3u)page[4*c+3]=7;
        pages.push_back(page);
    }
    SurfacePaintHostVector<GpuPaintArchiveNode,SurfacePaintHostMemoryKind::Archive> nodes;for(uint32_t f=0;f<2;++f){nodes.push_back(canonical->root(f)->node);nodes.back()[3]=7;}
    auto hot=GpuPaintWorkingPageArchive::prepare({},2u,17u,{{17u,{0,1},nodes,pages}});
    require(bool(hot),"nested physical archive");
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> converted;
    require(GpuPaintWorkingPageArchive::prepare_cold_history({hot},{},converted),"nested cold archive");
    std::atomic<bool> cancel{false};direct::Stats stats;
    QueryInput reference(canonical);auto expected=direct::query(reference,{0,1,0,7},1,cancel,stats,2);
    std::sort(expected.contours.begin(),expected.contours.end());
    require(!expected.members.empty()&&!expected.contours.empty(),"nested empty fixture");
    auto hybrid=std::make_shared<GpuPaintWorkingPageArchive>(*converted.front());
    require(hot->blocks.size()>1,"hybrid fixture needs multiple Page blocks");
    hybrid->blocks[0]=hot->blocks[0];
    for(const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive:{hot,converted.front(),std::shared_ptr<const GpuPaintWorkingPageArchive>(hybrid)}) {
        SurfacePaintHostMemoryScope scope(64u<<20u);
        {
            QueryInput input(archive);auto actual=direct::query(input,{0,1,0,7},1,cancel,stats,2);
            std::sort(actual.contours.begin(),actual.contours.end());
            require(actual.members==expected.members&&actual.contours==expected.contours,"current/canonical seam members or contours differ");
            input.adapter->copy_decode_stats(stats);
            require(stats.current_roots==2,"current roots bypassed decoder");
            require(archive==hot?stats.physical_pages>0:stats.cold_blocks>0,"wrong current Page provider");
            if(archive==hybrid)require(stats.physical_pages>0 && stats.cold_blocks>0,"hybrid root did not read both providers");
        }
        require(scope.used_bytes==0&&scope.valid,"parallel decoder lost scope accounting");
    }
    {
        SurfacePaintHostMemoryScope scope(1u<<20u); // cache must fail after earlier slots have been charged
        QueryInput input(converted.front());
        rejects([&]{direct::query(input,{0,1,0,7},1,cancel,stats,2);},"cold cache bypassed query budget");
        require(scope.used_bytes==0&&scope.valid,"partial cache admission leaked scope charges");
    }
    {
        SurfacePaintHostMemoryScope scope(64u<<20u);QueryInput input(converted.front());
        cancel=true;bool cancelled=false;try{direct::query(input,{0,1,0,7},1,cancel,stats,2);}catch(const direct::Cancelled&){cancelled=true;}
        require(cancelled&&scope.used_bytes==0,"cancelled current Page query continued or leaked");cancel=false;
    }
    // Corrupt only a private copy: preserve original authority on validation failure.
    auto broken=std::make_shared<GpuPaintWorkingPageArchive>(*hot);
    auto block=std::make_shared<GpuPaintWorkingPageArchive::Block>(*hot->blocks.front());
    (*block)[0][17]=99;broken->blocks[0]=block;
    QueryInput invalid(broken);
    rejects([&]{direct::query(invalid,{0,1,0,7},1,cancel,stats,2);},"stale Page generation was accepted");
    invalid.adapter->copy_decode_stats(stats);
    require(stats.physical_pages>0,"failed root lost its consumed read diagnostics");
    QueryInput unchanged(hot);auto again=direct::query(unchanged,{0,1,0,7},1,cancel,stats,2);
    require(again.members==expected.members,"failed decoder modified the frozen source");
}
inline void modified_lazy_read_order()
{
    // A physical root block overlays a multi-block lazy origin, just as after
    // a small brush operation. DFS revisits breadth-first source blocks; the
    // query must not re-encode thousands of unrelated Pages for each visit.
    SurfacePaintHierarchySnapshot snapshot;
    std::vector<SurfacePaintHierarchyNodeSnapshot> hierarchy;
    const auto tree=[&](auto&& self,SurfacePaintCellKey key,unsigned depth)->void {
        hierarchy.push_back({key,depth?SurfacePaintHierarchyNodeKind::Mixed:SurfacePaintHierarchyNodeKind::Uniform,
            depth?SurfacePaintState::Invalid:SurfacePaintState(((key.child_path >> (2u*(key.level-1u))) & 3u) == 3u ? 2u : 1u)});
        if(depth)for(uint32_t c=0;c<4;++c){SurfacePaintCellKey child;
            require(surface_paint_child_cell_key(key,SurfacePaintChild(c),child),"lazy child key");self(self,child,depth-1);}
    };
    tree(tree,{0,0,0},10);
    std::sort(hierarchy.begin(),hierarchy.end(),[](const auto& a,const auto& b){return a.key<b.key;});
    snapshot.nodes.assign(hierarchy.begin(),hierarchy.end());
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot,receipt),"lazy receipt");
    const auto canonical=CanonicalPageSource::create(receipt,1u,17u);
    require(bool(canonical),"lazy canonical");
    auto current=std::make_shared<GpuPaintWorkingPageArchive>(*canonical);
    current->blocks[0]=canonical->canonical_source->load_block(0);
    PageFill::PageRegionSource source;source.baseline.archive=current;
    source.geometry=std::make_shared<TriangleMesh>();
    PageFill::DirectPageArchiveQuery input(source,-1.f,{},false);
    const auto info=input.describe(0);
    SurfacePaintHostVector<direct::Row> rows(info.groups);
    CheckInput check;direct::SharedLedger ledger(check);std::atomic<bool> cancel{false};
    input.decode(0,rows.data(),info.groups,0,cancel,ledger);
    direct::Stats stats;input.copy_decode_stats(stats);
    std::cout << "Modified lazy encoded blocks=" << stats.encoded_blocks << " source blocks=" << canonical->blocks.size() << '\n';
    require(stats.current_roots==1&&stats.physical_pages>0&&stats.canonical_pages>0,"lazy fixture must combine providers");
    require(stats.encoded_blocks==0,"modified lazy decoder repeatedly encoded source blocks");
    // Compare the direct provider to the existing block encoder for every Page.
    GpuPaintArchiveReadCursor reference(*current), indexed(*current);
    for(uint32_t i=0;i<info.groups;++i){GpuPaintArchivePage a,b;
        require(reference.read_page(17u+i,a)&&indexed.read_query_page(17u+i,b)&&a==b,"indexed canonical Page differs");}
    const auto compare=[&](auto&& self,uint32_t token,unsigned depth,unsigned child)->void {
        if(!depth){require(token==(child==3?2u:1u),"lazy leaf color differs");return;}
        require((token&direct::branch)!=0u && (token&direct::mask)<rows.size(),"lazy mixed token missing");
        for(unsigned c=0;c<4;++c)self(self,rows[token&direct::mask][c],depth-1,c);
    };
    compare(compare,direct::branch,10,0);
    // The same current tree after cold conversion must not thrash an eight-block
    // cache. Assert actual verified block reads, not a machine-specific timer.
    auto physical=std::make_shared<GpuPaintWorkingPageArchive>(*canonical);
    for(uint32_t b=0;b<physical->blocks.size();++b)
        physical->blocks[b]=canonical->canonical_source->load_block(b);
    physical->canonical_source.reset();
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
    require(GpuPaintWorkingPageArchive::prepare_cold_history({physical},{},cold),"large cold conversion");
    source.baseline.archive=cold.front();
    PageFill::DirectPageArchiveQuery cold_input(source,-1.f,{},false);
    cold_input.decode(0,rows.data(),info.groups,0,cancel,ledger);
    cold_input.copy_decode_stats(stats);
    std::cout << "Modified cold block reads=" << stats.cold_blocks << " source blocks=" << physical->blocks.size() << '\n';
    require(stats.cold_blocks<=physical->blocks.size()+1u,"modified cold decoder reread entire blocks");
    require(stats.current_roots==1&&stats.physical_pages==0&&stats.cold_blocks>0,"large cold fixture route");
    compare(compare,direct::branch,10,0);
}
inline void run()
{
    const auto before=surface_paint_host_memory().stats().used_bytes;
    {
        // Exactly the address of the old canonical root, but newer generation/colors.
        SurfacePaintHierarchySnapshot snapshot;
        snapshot.nodes.push_back({{0u,0u,0u},SurfacePaintHierarchyNodeKind::Mixed,SurfacePaintState::Invalid});
        for(uint32_t c=0;c<4;++c)snapshot.nodes.push_back({{0u,1u,c},SurfacePaintHierarchyNodeKind::Uniform,SurfacePaintState(c)});
        SurfacePaintSparseStructuralSnapshotReceipt receipt;
        require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot,receipt),"direct fixture receipt");
        const auto canonical=CanonicalPageSource::create(receipt,1u,17u);
        require(bool(canonical),"direct fixture canonical");
        auto hot=GpuPaintWorkingPageArchive::prepare({},1u,17u,{{17u,{0u},{mixed(17u)},{payload(4u)}}});
        require(bool(hot),"direct fixture current physical");
        decoded(hot,{4u,5u,6u,7u});
        // Real brush Pages may still contain a uniform four-child subtree.
        // The semantic digest folds it, while the physical census must not.
        auto uniform=payload(6u);
        for(uint32_t c=0;c<4;++c){const auto n=leaf(6u);std::copy(n.begin(),n.end(),uniform.begin()+4*c);}
        const auto folded=GpuPaintWorkingPageArchive::prepare({},1u,17u,{{17u,{0u},{mixed(17u)},{uniform}}});
        require(folded && (folded->root(0)->node[1]&7u)==3u && folded->root(0)->logical_digest.explicit_node_count==1u,
            "folded digest fixture must retain its physical Page");
        decoded(folded,{6u,6u,6u,6u});
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
        require(GpuPaintWorkingPageArchive::prepare_cold_history({hot},{},cold) && cold.size()==1,"direct fixture cold");
        decoded(cold.front(),{4u,5u,6u,7u});
        auto shadow=std::make_shared<GpuPaintWorkingPageArchive>(*hot);
        shadow->canonical_source=canonical->canonical_source;
        decoded(shadow,{4u,5u,6u,7u});
        shadow=std::make_shared<GpuPaintWorkingPageArchive>(*cold.front());
        shadow->canonical_source=canonical->canonical_source;
        decoded(shadow,{4u,5u,6u,7u});
        auto newest=std::make_shared<GpuPaintWorkingPageArchive::Block>(*hot->blocks[0]);
        const auto changed=payload(8u);
        std::copy_n(changed.begin(),16u,newest->front().begin());
        shadow->blocks[0]=newest;
        decoded(shadow,{8u,9u,10u,11u});
        trees_and_protections();
        modified_lazy_read_order();
    }
    require(surface_paint_host_memory().stats().used_bytes==before,"direct current Page decoder leaked memory");
    std::cout << "Direct current physical/cold Page precedence passed\n";
}
}
