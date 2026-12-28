#include "slic3r/GUI/GpuSurfacePaint/Fill/PageFillClickQuery.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageFillBatch.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Operations/PageRegionEditTask.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityRuntimeRestore.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageRegionSession.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageGap.hpp"
#include "page_hover/hierarchy/CpuPageRegionGraphReplay.hpp"
#include <future>
#include <iostream>
#include <thread>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace fill=PageFill;
namespace cpu=fill::cpu_sparse;
using Clock=std::chrono::steady_clock;
static void require(bool value,const char* reason){if(!value)throw std::runtime_error(reason);}

struct Fixture {
    std::shared_ptr<TriangleMesh> mesh=std::make_shared<TriangleMesh>();
    std::shared_ptr<SurfacePaintFacetTopology> topology=std::make_shared<SurfacePaintFacetTopology>();
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner=std::make_shared<GpuPaintCanonicalStoreOwner>();
    std::shared_ptr<std::atomic<bool>> cancel=std::make_shared<std::atomic<bool>>(false);
    Fixture(bool red_fixture=true) {
        mesh->its.vertices={{0,0,0},{1,0,0},{0,1,0},{1,1,0}};
        mesh->its.indices={{0,1,2},{1,3,2}};
        PaintTopologyBuildReport topology_report;
        require(surface_paint_build_facet_topology(mesh->its,*topology,topology_report)==PaintTopologyBuildResult::Success,"topology");
        if(!red_fixture)return;
        auto origin=CanonicalPageSource::create_default(2,SurfacePaintState(1));
        GpuPaintCanonicalStoreShadowReport report;
        require(owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(origin,{1,1,1,0}),8,report)==
            GpuPaintCanonicalStoreShadowStatus::Seeded,"owner seed");
        GpuPaintRegionEdit edit;edit.validated_source_facets=2;
        for(uint32_t path=0;path<1024;++path)if((path%4)!=3)edit.cells.push_back({{0,5,path},2});
        edit.cells.push_back({{1,0,0},2});
        publish(edit);
    }
    void publish(GpuPaintRegionEdit edit) {
        std::sort(edit.cells.begin(),edit.cells.end(),[](const auto& a,const auto& b) {
            if(a.key.facet_id!=b.key.facet_id)return a.key.facet_id<b.key.facet_id;
            GpuPaintRegionInterval x,y;require(gpu_paint_region_key_interval(a.key,x)&&gpu_paint_region_key_interval(b.key,y),"fixture keys");
            return x.lo<y.lo;
        });
        const auto base=owner->current_page_baseline();edit.base_revision=base.revision;
        auto revision=base.revision;++revision.commit_revision;++revision.stroke_id;
        auto candidate=gpu_paint_prepare_page_region_edit(base,edit,revision,cancel);
        require(candidate.status==GpuPaintTerminalPageCandidateStatus::Prepared && candidate.receipt,candidate.error.c_str());
        auto retention=owner->preflight_page_publication(candidate.receipt,revision,candidate.receipt->page_semantic_identity());
        GpuPaintCanonicalStorePublicationToken transaction;GpuPaintCanonicalStoreShadowReport report;
        require(owner->publish_terminal_page_transaction(candidate.receipt,revision,candidate.receipt->page_semantic_identity(),
            8,retention,transaction,report)==GpuPaintCanonicalStoreShadowStatus::Published &&
            owner->commit_page_publication(transaction),"publish");
    }
    fill::PageRegionSource source() {
        fill::PageRegionSource result;result.owner=owner;result.geometry=mesh;result.topology=topology;
        result.mesh_revision=1;result.baseline=owner->current_page_baseline();
        require(owner->capture_page_history_snapshot(owner->current(),result.history)==
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared,"history snapshot");
        fill::PageRegionSource::check(&result);return result;
    }
    void cold() {
        GpuPaintCanonicalStoreColdHistoryReport report;
        auto signal=std::make_shared<std::promise<void>>();auto ready=signal->get_future();
        auto task=owner->prepare_cold_history(report,[signal]{signal->set_value();});
        require(task && ready.wait_for(std::chrono::seconds(10))==std::future_status::ready &&
            owner->poll_cold_history(task,report)==GpuPaintCanonicalStoreColdHistoryStatus::Ready,"cold preparation");
        GpuPaintCanonicalStorePublicationToken transaction;
        require(owner->adopt_cold_history(task,transaction,report) && owner->commit_page_publication(transaction),"cold adoption");
        const auto retired=task->retirement_slot();task.reset();
        const auto deadline=Clock::now()+std::chrono::seconds(10);
        while(!retired.expired() && Clock::now()<deadline)std::this_thread::sleep_for(std::chrono::milliseconds(1));
        require(retired.expired(),"cold worker retirement");
    }
};

template<class F> static void rejects(F&& action,const char* message) {
    bool rejected=false;try{action();}catch(const std::exception&){rejected=true;}require(rejected,message);
}

static void seed_native(Fixture& f,const TriangleSelector::TriangleSplittingData& wire)
{
    GpuPaintAuthorityReloadImportRequest request;
    request.volume_id=1;request.facet_count=uint32_t(f.mesh->its.indices.size());request.structural_node_budget=1000;request.new_epoch_revision={1,1,0,0};
    GpuPaintSparseHierarchyStoreOwner imported;
    GpuPaintAuthorityReloadImportReport import_report;
    require(gpu_paint_import_authority_store_from_annotation(wire,request,imported,import_report)==
        GpuPaintAuthorityReloadImportStatus::Imported,"native selector baseline");
    const auto receipt=imported.store.snapshot_receipt();
    const auto archive=CanonicalPageSource::create(receipt,request.facet_count);
    auto baseline=std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_store_projection(archive,receipt,request.new_epoch_revision,
        receipt.identity(),request.facet_count,SurfacePaintState::Unpainted,*baseline),"native Page baseline");
    GpuPaintCanonicalStoreShadowReport report;
    require(f.owner->seed_store_projection(baseline,request.new_epoch_revision,receipt.identity(),
        receipt.hierarchy_shared(),8,report)==GpuPaintCanonicalStoreShadowStatus::Seeded,"native Page owner");
}

static auto hover_session(Fixture& f,bool direct=true)
{
    auto captured=std::make_shared<fill::PageRegionSource>(f.source());
    cpu::RegionSession::Input input{{f.mesh,captured,fill::PageRegionSource::check}};
    input.make_source=[](const void* p,cpu::RegionSession::Progress progress,void* context)->std::unique_ptr<cpu::Source> {
        const auto& source=*static_cast<const fill::PageRegionSource*>(p);
        return std::make_unique<cpu::PageSource>(*source.owner,*source.topology,progress,context);
    };
    input.source_stats=[](const cpu::Source& source) {
        return cpu::RegionSession::SourceStats{static_cast<const cpu::PageSource&>(source).page_reads()};
    };
    if(direct)input.direct_query=[](const void* p,cpu::Source&,const cpu::RegionSession::Request& request,const cpu::Key& seed,
        uint32_t material,cpu::Selection& output,cpu::direct::Stats& stats,cpu::direct::WholeFaceIndex& whole_faces) {
        fill::DirectPageArchiveQuery input(*static_cast<const fill::PageRegionSource*>(p),request.angle,{},false);
        output=cpu::direct::query(input,seed,material,*request.cancelled,stats,
            std::thread::hardware_concurrency(),input.whole_faces(whole_faces));
        return true;
    };
    return cpu::RegionSession::create(std::move(input));
}

struct Leaf {unsigned node;cpu::Key key;Vec3f center;std::array<float,3> bary;};

static std::vector<Leaf> native_leaves(const TriangleSelector& selector,unsigned roots)
{
    std::vector<Leaf> leaves;
    const auto collect=[&](auto&& self,unsigned node,cpu::Key key)->void {
        const auto& t=selector.get_triangles()[node];
        if(t.is_split()) {
            for(unsigned c=0;c<=unsigned(t.number_of_split_sides());++c) {
                auto next=key;next[1]|=c<<(2*key[3]);++next[3];
                self(self,t.children[c],next);
            }
        }else {
            Vec3f point=Vec3f::Zero();
            for(int v:t.verts_idxs)point+=selector.get_vertices()[v].v/3.f;
            const auto x=point.x(),y=point.y();
            leaves.push_back({node,key,point,key[0]!=1?std::array<float,3>{1-x-y,x,y}:std::array<float,3>{1-y,x+y-1,1-x}});
        }
    };
    for(unsigned root=0;root<roots;++root)collect(collect,root,{root,0,0,0});
    return leaves;
}

// The fixture projects injectively to XY on roots 0 and 1. Its seam and all
// child vertices use exactly representable dyadic coordinates. Root 2, when
// present, duplicates root 0's coordinates with distinct source vertex IDs.
static bool shares_edge(const TriangleSelector& selector,const Leaf& first,const Leaf& second)
{
    if(first.key[0]!=second.key[0] && (first.key[0]==2 || second.key[0]==2))return false;
    const auto& v=selector.get_vertices();const auto& t=selector.get_triangles();
    for(unsigned i=0;i<3;++i)for(unsigned j=0;j<3;++j) {
        const auto &a=v[t[first.node].verts_idxs[i]].v,&b=v[t[first.node].verts_idxs[(i+1)%3]].v;
        const auto &c=v[t[second.node].verts_idxs[j]].v,&d=v[t[second.node].verts_idxs[(j+1)%3]].v;
        if((b-a).cross(c-a).z()!=0 || (b-a).cross(d-a).z()!=0)continue;
        const int k=a.x()==b.x()?1:0;
        if(std::max(std::min(a[k],b[k]),std::min(c[k],d[k]))<
            std::min(std::max(a[k],b[k]),std::max(c[k],d[k])))return true;
    }
    return false;
}

static std::vector<const Leaf*> geometric_component(const TriangleSelector& selector,
    const std::vector<Leaf>& leaves,const Leaf& seed,bool block_crease,const TriangleSelector::ClippingPlane& clip)
{
    const auto& triangles=selector.get_triangles();
    std::vector<const Leaf*> queue{&seed};
    for(size_t i=0;i<queue.size();++i)for(const auto& leaf:leaves) {
        const auto& t=triangles[leaf.node];
        if(triangles[seed.node].get_state()!=t.get_state() || (block_crease && queue[i]->key[0]!=leaf.key[0]) ||
            std::find(queue.begin(),queue.end(),&leaf)!=queue.end() || !shares_edge(selector,*queue[i],leaf))continue;
        if(clip.is_active() && std::any_of(t.verts_idxs.begin(),t.verts_idxs.end(),[&](int vertex) {
            return clip.is_mesh_point_clipped(selector.get_vertices()[vertex].v);
        }))continue;
        queue.push_back(&leaf);
    }
    return queue;
}

static void check_selector_members(const std::vector<SurfacePaintCellKey>& keys,const std::vector<Leaf>& leaves,
    const Leaf& seed,const std::vector<const Leaf*>& queue)
{
    for(const auto& leaf:leaves) {
        const auto expected=std::find(queue.begin(),queue.end(),&leaf)!=queue.end();
        const SurfacePaintCellKey native_key{leaf.key[0],uint16_t(leaf.key[3]),leaf.key[1]};
        const bool selected=std::any_of(keys.begin(),keys.end(),[&](const auto& key){
            return surface_paint_cell_is_ancestor(key,native_key);
        });
        if(selected!=expected)
            std::cerr<<"selector seed "<<seed.key[0]<<"/"<<seed.key[1]<<" depth "<<seed.key[3]
                <<" leaf "<<leaf.key[0]<<"/"<<leaf.key[1]<<" depth "<<leaf.key[3]
                <<" expected="<<expected<<" selected="<<selected<<'\n';
        require(selected==expected,"adaptive selector-key Fill differs from geometric edge overlap");
    }
}

static void nested_native_components(bool vertex_only)
{
    // Root 0 is bisected. Only its first child is red-refined. Its two
    // half-median edges meet one coarse oblique edge. Root 1 shares the
    // reversed source seam and has a trisect with a full inherited edge.
    Fixture f(false);
    TriangleSelector::TriangleSplittingData wire;
    const auto put=[&](unsigned n){for(unsigned i=0;i<4;++i)wire.bitstream.push_back((n>>i)&1u);};
    wire.triangles_to_split.emplace_back(0,0);
    put(1);put(4);put(3);
    if(vertex_only){put(4);put(4);put(8);put(8);} // Two state-2 corners sharing just the AB midpoint.
    else {put(8);put(4);put(8);put(4);}
    wire.triangles_to_split.emplace_back(1,int(wire.bitstream.size()));
    put(6);put(4);put(8);put(4);wire.used_states[1]=wire.used_states[2]=true;
    TriangleSelector selector(*f.mesh);selector.deserialize(wire,false);
    seed_native(f,wire);auto source=f.source();auto session=hover_session(f);
    const auto leaves=native_leaves(selector,2);
    for(const auto& seed:leaves) {
        const auto queue=geometric_component(selector,leaves,seed,false,{});
        std::vector<SurfacePaintCellKey> keys;
        TriangleSelector::FillRegionCellsReport selector_report;
        require(selector.build_fill_region_cells({{seed.center,int(seed.key[0])}},9,-1,
            1u<<20,leaves.size(),keys,selector_report),"adaptive selector-key query rejected");
        check_selector_members(keys,leaves,seed,queue);
        fill::ClickQueryStats stats;
        auto click=fill::query_click_members(source,seed.key[0],seed.bary,9,-1,*f.cancel,Clock::now()+std::chrono::seconds(30),stats);
        cpu::RegionSession::Request request;request.root[0]=seed.key[0];request.bary=seed.bary;
        const auto id=session->submit(request);const auto deadline=Clock::now()+std::chrono::seconds(30);
        auto lease=session->poll(id);
        while(!lease && Clock::now()<deadline){std::this_thread::sleep_for(std::chrono::milliseconds(1));lease=session->poll(id);}
        require(bool(lease),"adaptive worker hover deadline");
        const auto& result=lease->result();require(result.complete,result.error.data());
        require(result.direct_used && !stats.exact_fallback,"adaptive hover/click left the direct query path");
        for(const auto& leaf:leaves) {
            const auto expected=std::find(queue.begin(),queue.end(),&leaf)!=queue.end();
            if(vertex_only && seed.key==cpu::Key{0,0,0,2} && leaf.key==cpu::Key{0,4,0,2})
                require(!expected,"vertex-only fixture accidentally has a connecting edge");
            const auto hover=cpu::frozen_selection_member(result.selected,leaf.key[0],leaf.bary);
            const auto clicked=cpu::frozen_selection_member(click.members->selection,leaf.key[0],leaf.bary);
            if(hover) {
                const auto triangle=cpu::frozen_member_triangle(result.selected,*hover);
                const auto& native=selector.get_triangles()[leaf.node];
                for(unsigned i=0;i<3;++i) {
                    const auto& vertex=selector.get_vertices()[native.verts_idxs[i]].v;
                    const double u=double(triangle[i][0])/cpu::detail::D,v=double(triangle[i][1])/cpu::detail::D;
                    const double x=leaf.key[0]?1.-v:u,y=leaf.key[0]?u+v:v;
                    require(x==vertex.x() && y==vertex.y(),"frozen world-boundary triangle differs from selector");
                }
            }
            if(bool(hover)!=expected || hover!=clicked || (hover && *hover!=leaf.key)) {
                std::cerr<<"seed "<<seed.key[0]<<"/"<<seed.key[1]<<" depth "<<seed.key[3]<<" vs leaf "<<leaf.key[0]<<"/"<<leaf.key[1]<<" depth "<<leaf.key[3]
                    <<" native "<<expected<<" hover "<<bool(hover)<<" click "<<bool(clicked)<<" native state "<<int(selector.get_triangles()[leaf.node].get_state())
                    <<" seed state "<<click.material<<" physical "<<click.seed[0]<<"/"<<click.seed[1]<<" members";
                for(const auto& key:result.selected.members)std::cerr<<" "<<key[0]<<"/"<<key[1]<<"/"<<key[3];
                std::cerr<<'\n';
            }
            require(bool(hover)==expected && hover==clicked && (!hover || *hover==leaf.key),
                "adaptive hover/click differs from selector edge overlap");
        }
    }
    session->shutdown();
    GpuPaintRegionEdit edit;edit.validated_source_facets=2;edit.cells={{{0,1,1},4}};
    f.publish(edit);auto edited=f.source();fill::ClickQueryStats stats;
    const auto click=fill::query_click_members(edited,0,{0.f,0.f,1.f},9,-1,*f.cancel,Clock::now()+std::chrono::seconds(30),stats);
    require(click.material==4 && click.seed==cpu::Key{0,1,0,1},"Page edit changed bisection geometry");
    edit.cells={{{0,1,2},5}};
    rejects([&]{f.publish(edit);},"Page edit accepted an inactive child");
    require(f.source().baseline.archive==edited.baseline.archive,"invalid Page edit changed the predecessor");
}

static void rotated_selector_components()
{
    TriangleMesh mesh;
    mesh.its.vertices={{0,0,0},{1,0,0},{0,1,0},{1,1,1},{0,0,0},{1,0,0},{0,1,0}};
    mesh.its.indices={{0,1,2},{1,3,2},{4,5,6}};
    size_t cases=0;
    for(unsigned bisect:{1u,5u,9u})for(unsigned trisect:{2u,6u,10u}) {
        TriangleSelector::TriangleSplittingData wire;
        const auto put=[&](unsigned n){for(unsigned i=0;i<4;++i)wire.bitstream.push_back((n>>i)&1u);};
        wire.triangles_to_split.emplace_back(0,0);
        for(unsigned n:{bisect,4u,3u,8u,4u,8u,4u})put(n);
        wire.triangles_to_split.emplace_back(1,int(wire.bitstream.size()));
        for(unsigned n:{trisect,4u,8u,4u})put(n);
        wire.triangles_to_split.emplace_back(2,int(wire.bitstream.size()));put(4u);
        wire.used_states[1]=wire.used_states[2]=true;
        TriangleSelector selector(mesh);
        selector.deserialize(wire,false);
        const auto leaves=native_leaves(selector,3);
        const TriangleSelector::ClippingPlane plane({1.f,0.f,0.f,.5f});
        for(const auto& seed:leaves)for(float angle:{-1.f,10.f})for(bool clipped:{false,true}) {
            const TriangleSelector::ClippingPlane clip=clipped?plane:TriangleSelector::ClippingPlane{};
            const auto queue=geometric_component(selector,leaves,seed,angle==10.f,clip);
            const std::vector<TriangleSelector::FillRegionSeed> seeds{{seed.center,int(seed.key[0])}};
            const std::vector<SurfacePaintCellKey> previous{{99,0,0}};
            auto keys=previous;
            TriangleSelector::FillRegionCellsReport report;
            require(selector.build_fill_region_cells(seeds,9,angle,1u<<20,leaves.size(),keys,report,clip),
                "rotated adaptive selector refused");
            check_selector_members(keys,leaves,seed,queue);
            const auto peak=report.peak_workspace_bytes;
            auto out=previous;
            require(!selector.build_fill_region_cells(seeds,9,angle,peak-1,leaves.size(),out,report,clip) &&
                std::string(report.reason)=="host_budget" && out==previous,"short adaptive workspace changed output");
            require(!selector.build_fill_region_cells(seeds,9,angle,peak,keys.size()-1,out,report,clip) &&
                std::string(report.reason)=="cell_limit" && out==previous,"short adaptive key limit changed output");
            require(selector.build_fill_region_cells(seeds,9,angle,peak,keys.size(),out,report,clip) &&
                out==keys,"exact adaptive workspace or output limit changed selection");
            ++cases;
        }
    }
    std::cout<<"AdaptiveSelector rotated_filter_cases="<<cases<<" exact_and_short_budgets=1 isolated_coincident_root=1\n";
}

static void deep_page_click()
{
    namespace replay=PageHoverTest::cpu_sparse::region_graph_replay;
    auto input=std::make_shared<replay::Input>();
    input->labels={0x80000000u};input->links.assign(1,{});
    for(uint32_t depth=0;depth<31;++depth)
        input->groups.push_back({depth==30?1u:0x80000000u|(depth+1),depth==0?2u:1u,0u,0x40000001u});
    SurfacePaintHostMemoryScope scope(fill::ContourLimits::hover_host_bytes);
    replay::Fixture page(input);
    const auto hit=cpu::page_hit(page,0,{1,0,0});
    require(hit.key[3]==31 && hit.material==1,"deep physical click seed");
    for(float angle:{-1.f,30.f}) {
        const auto selected=fill::exact_click_members(page,hit,input->mesh,angle);
        require(selected.members.size()==1 && selected.members[0]==cpu::Key{0,0,0,1} &&
            cpu::frozen_selection_member(selected,0,{1,0,0})==selected.members[0],"deep click canonical fallback");
    }

    auto mixed=std::make_shared<replay::Input>();
    mixed->labels={0x80000000u};mixed->links.assign(1,{});
    for(uint32_t depth=0;depth<17;++depth)
        mixed->groups.push_back({depth==16?2u:0x80000000u|(depth+1),1u,0u,0x40000001u});
    replay::Fixture mixed_page(mixed);
    const auto deep_hit=cpu::page_hit(mixed_page,0,{1,0,0});
    require(deep_hit.key[3]==17 && deep_hit.material==2,"canonical-depth fixture seed");
    for(float angle:{-1.f,30.f}) {
        bool rejected=false;
        try {(void)fill::exact_click_members(mixed_page,deep_hit,mixed->mesh,angle);}
        catch(const std::runtime_error& error){rejected=std::string(error.what()).find("canonical depth")!=std::string::npos;}
        require(rejected,"click fallback admitted canonical depth 17");
    }
}

// The public remapper admits physical depth 30. Its depth guard is independent
// of the row-reader query above and of the canonical edit-key depth.
static void deep_archive_click()
{
    Fixture f(false);
    constexpr uint32_t base=9;
    const SurfacePaintRevision previous{1,1,1,0},revision{1,1,2,1};
    auto origin=CanonicalPageSource::create_default(2,SurfacePaintState(0),base);
    const auto branch=[](uint32_t page) -> GpuPaintArchiveNode {return {255,11,page,1};};
    const auto uniform=[](uint32_t state) -> GpuPaintArchiveNode {return {state,1,UINT32_MAX,0};};
    const auto checkpoint=[&](uint32_t levels) {
        GpuPaintArchiveInput input{base,{0},{branch(base)},{}};
        for(uint32_t depth=0;depth<levels;++depth) {
            GpuPaintArchivePage page{};
            const std::array<GpuPaintArchiveNode,4> children{
                depth+1==levels?uniform(1):branch(base+depth+1),uniform(depth==0?2:1),
                kGpuPaintInactiveArchiveNode,kGpuPaintInactiveArchiveNode};
            for(unsigned c=0;c<4;++c)std::copy(children[c].begin(),children[c].end(),page.begin()+4*c);
            page[16]=UINT32_MAX;page[17]=1;page[18]=3;input.pages.push_back(page);
        }
        return GpuPaintWorkingPageArchive::prepare(origin,2,base,{input});
    };
    auto archive=checkpoint(30);
    require(archive && !checkpoint(31),"archive admission must distinguish depth 30 and 31");
    GpuPaintCanonicalStoreShadowReport report;
    require(f.owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(origin,previous),8,report)==
        GpuPaintCanonicalStoreShadowStatus::Seeded,"deep archive baseline");
    auto receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(archive,revision,2,
        SurfacePaintState(0),1,1,origin->page_semantic_tree->identity,GpuPaintCanonicalPageAuthorityOperation::Brush,*receipt)==
        GpuPaintTerminalPageCandidateStatus::Prepared,"deep archive receipt");
    const auto identity=receipt->page_semantic_identity();
    auto retention=f.owner->preflight_page_publication(receipt,revision,identity);
    GpuPaintCanonicalStorePublicationToken transaction;
    require(f.owner->publish_terminal_page_transaction(receipt,revision,identity,8,retention,transaction,report)==
        GpuPaintCanonicalStoreShadowStatus::Published && f.owner->commit_page_publication(transaction),"deep archive publish");
    auto source=f.source();
    for(float angle:{-1.f,30.f}) {
        fill::ClickQueryStats stats;
        const auto click=fill::query_click_members(source,0,{1,0,0},9,angle,*f.cancel,Clock::now()+std::chrono::seconds(30),stats);
        require(!stats.exact_fallback && click.material==1 && click.seed[3]==30 && click.members->selection.members.size()==1 &&
            click.members->selection.members[0]==cpu::Key{0,0,0,1},"admitted deep archive click");
    }
}

static void translated_gap_area()
{
    Fixture f(false);
    f.mesh->its.vertices={{1048576.f,0,0},{1048576.375f,0,0},{1048576.f,1,0},{1048576.375f,1,0}};
    TriangleSelector::TriangleSplittingData wire;
    wire.triangles_to_split.emplace_back(0,0);
    for(unsigned nibble:{1u,8u,4u})for(unsigned bit=0;bit<4;++bit)wire.bitstream.push_back((nibble>>bit)&1u);
    wire.used_states[1]=wire.used_states[2]=true;
    TriangleSelector selector(*f.mesh);selector.deserialize(wire,false);
    const auto& leaf=selector.get_triangles()[selector.get_triangles()[0].children[1]];
    const auto& v=selector.get_vertices();
    const auto &a=v[leaf.verts_idxs[0]].v,&b=v[leaf.verts_idxs[1]].v,&c=v[leaf.verts_idxs[2]].v;
    constexpr float threshold=.11f;
    const float native_area=.5f*(b-a).cross(c-a).norm();
    require(native_area==.125f && native_area>=threshold,"native rounded midpoint threshold");
    seed_native(f,wire);const auto source=f.source();
    std::shared_ptr<const cpu::GapAnalysis> gaps;
    {
        SurfacePaintHostMemoryScope quota(cpu::gap_detail::TaskLimit);
        cpu::PageSource page(*source.owner,*source.topology);
        cpu::GapOptions options;options.maximum=1.f;
        gaps=cpu::analyze_gaps(page,*f.mesh,[]{},options);
    }
    const auto component=std::find_if(gaps->components.begin(),gaps->components.end(),[&](const auto& part) {
        return part.count==1 && gaps->members[part.first]==cpu::Key{0,1,0,1};
    });
    require(component!=gaps->components.end() && component->area==.09375f,"Page determinant area on translated mesh");
    SurfacePaintHostMemoryScope quota(cpu::gap_detail::TaskLimit);
    const auto region=cpu::make_gap_region(*gaps,threshold,source.baseline.revision,[]{});
    require(std::any_of(region->cells.begin(),region->cells.end(),[&](const auto& cell){
        return cell.key==SurfacePaintCellKey{0,1,1} && cell.target==component->target;
    }),"Page threshold missed translated bisect child");
}

static void adaptive_selector_clicks()
{
    for(unsigned sides : {1u,2u}) for(unsigned special : {0u,1u,2u}) {
        Fixture f(false);
        TriangleSelector::TriangleSplittingData wire;
        wire.triangles_to_split.emplace_back(0,0);
        const auto nibble=[&](unsigned value) {
            for(unsigned bit=0;bit<4;++bit)wire.bitstream.push_back((value>>bit)&1u);
        };
        nibble((special<<2)|sides);
        for(int child=int(sides);child>=0;--child) {
            const unsigned state=1u+child;
            nibble(state<3u?state<<2:12u);
            if(state==3u)nibble(0u);
            wire.used_states[state]=true;
        }
        TriangleSelector selector(*f.mesh);
        selector.deserialize(wire,false);
        seed_native(f,wire);
        auto source=f.source();
        std::array<float,3> tie{};tie[special]=.5f;
        tie[(special+1)%3]=.25f;tie[(special+2)%3]=.25f;
        cpu::PageSource page(*source.owner,*source.topology,nullptr,nullptr);
        require(cpu::page_hit(page,0,tie).key==cpu::Key{0,0,0,1},"adaptive tie missed lowest child");
        std::shared_ptr<const cpu::GapAnalysis> gaps;
        {
            SurfacePaintHostMemoryScope quota(cpu::gap_detail::TaskLimit);
            cpu::PageSource gap_page(*source.owner,*source.topology);
            cpu::GapOptions options;options.maximum=1.f;
            gaps=cpu::analyze_gaps(gap_page,*f.mesh,[]{},options);
        }
        for(unsigned c=0;c<=sides;++c) {
            const auto& t=selector.get_triangles()[selector.get_triangles()[0].children[c]];
            const auto& vertices=selector.get_vertices();
            const auto &a=vertices[t.verts_idxs[0]].v,&b=vertices[t.verts_idxs[1]].v,&d=vertices[t.verts_idxs[2]].v;
            const float native_area=.5f*(b-a).cross(d-a).norm();
            const auto component=std::find_if(gaps->components.begin(),gaps->components.end(),[&](const auto& candidate) {
                return candidate.count==1 && gaps->members[candidate.first]==cpu::Key{0,c,0,1};
            });
            require(component!=gaps->components.end() && component->area==native_area,"Gap area differs from native selector triangle");
            Vec3f center=Vec3f::Zero();
            for(int i:t.verts_idxs)center+=selector.get_vertices()[i].v/3.f;
            const std::array<float,3> bary{1.f-center.x()-center.y(),center.x(),center.y()};
            fill::ClickQueryStats stats;
            cpu::PageSource page(*source.owner,*source.topology,nullptr,nullptr);
            const auto hit=cpu::page_hit(page,0,bary);
            const auto physical=cpu::physical_leaf_selection(hit);
            const auto scale=uint32_t(1)<<31;
            for(unsigned e=0;e<3;++e) {
                const auto& a=selector.get_vertices()[t.verts_idxs[e]].v;
                const auto& b=selector.get_vertices()[t.verts_idxs[(e+1)%3]].v;
                std::array<uint32_t,2> lo{uint32_t(a.x()*scale),uint32_t(a.y()*scale)};
                std::array<uint32_t,2> hi{uint32_t(b.x()*scale),uint32_t(b.y()*scale)};
                if(hi<lo)std::swap(hi,lo);
                require(physical.contours[e]==cpu::DrawEdge{0,lo[0],lo[1],hi[0],hi[1],0,0,0},
                    "physical contour differs from native selector endpoints");
            }
            const auto click=fill::query_click_members(source,0,bary,9,-1,*f.cancel,Clock::now()+std::chrono::seconds(30),stats);
            require(!stats.exact_fallback,"native bisection/trisection click fell back to generic traversal");
            require(click.material==uint32_t(t.get_state()) && click.members->selection.members.size()==1 &&
                click.members->selection.members[0]==cpu::Key{0,c,0,1},"Page click differs from native selector leaf");
        }
    }
}

#include "FillTopologyBarrierRegression.hpp"

int main()try {
    topology_barrier_regression::run();
    cpu::SplitTrail packed;
    for(unsigned depth=0;depth<31;++depth)packed.set(depth,SurfacePaintSubdivision(1+depth%6));
    for(unsigned depth=0;depth<31;++depth) {
        const auto split=unsigned(packed.at(depth));
        require(split==1+depth%6,"adaptive depth-31 trail round trip");
        for(unsigned i=0;i<3;++i) {
            const auto bit=3*depth+i;
            require(((packed.bits[bit/32]>>(bit%32))&1u)==((split>>i)&1u),"pending split wire bit order");
        }
    }
    deep_page_click();deep_archive_click();translated_gap_area();adaptive_selector_clicks();nested_native_components(false);nested_native_components(true);
    rotated_selector_components();
    const auto initial=surface_paint_host_memory().stats().used_bytes;
    {
        Fixture f;auto source=f.source();fill::ClickQueryStats hot_stats,cold_stats;
        const std::array<float,3> bary{.9f,.05f,.05f};
        auto selected=fill::query_click_members(source,0,bary,5,-1,*f.cancel,Clock::now()+std::chrono::seconds(30),hot_stats);
        require(selected.members && !selected.members->selection.members.empty(),"hot members");
        require(hot_stats.query.phase==std::string("complete") && hot_stats.query.contours_ms==0 &&
            hot_stats.query.raw_contours==0,"click computed display work");
        {
            SurfacePaintHostMemoryScope scope(cpu::kFillHostLimitBytes);
            cpu::PageSource page(*source.owner,*source.topology,nullptr,nullptr,nullptr,32,256,true,1,false,
                Clock::now()+std::chrono::seconds(30),cpu::kFillHostLimitBytes);
            cpu::FillBatchStats stats;
            auto expected=cpu::build_fill_batch(page,1,[&](size_t){return cpu::FillBatchSeed{0,bary};},5,
                source.baseline.revision,nullptr,stats,[]{});
            cpu::FillMembers::Admission retained(scope,*selected.members);
            auto actual=cpu::make_fill_region(selected.members->selection,selected.material,5,2,
                source.baseline.revision,scope.used_bytes,[]{});
            require(expected->cell_count()==actual->cell_count(),"fast/precise cell count differs");
            for(size_t i=0;i<actual->cell_count();++i)require(expected->cell_at(i).key==actual->cell_at(i).key &&
                expected->cell_at(i).target==actual->cell_at(i).target,"fast/precise exact cells differ");
        }
        {
            fill::ClickQueryStats stats;
            auto noop=fill::query_click_members(source,0,bary,2,-1,*f.cancel,Clock::now()+std::chrono::seconds(30),stats);
            SurfacePaintHostMemoryScope scope(cpu::kFillHostLimitBytes);
            cpu::FillMembers::Admission retained(scope,*noop.members);
            auto unchanged=cpu::make_fill_region(noop.members->selection,noop.material,2,2,
                source.baseline.revision,scope.used_bytes,[]{});
            require(unchanged->cell_count()==0,"target-colored click was not a successful no-op");
        }
        require(!source.rebind_exact_cold(),"unchanged source is not a migration");
        f.cold();
        require(!f.owner->page_history_snapshot_is_current(source.history),"fixture failed to invalidate old snapshot");
        auto rebound=source.rebind_exact_cold();
        require(bool(rebound),"verified cold migration lost completed selection reuse");
        require(rebound->baseline.revision==source.baseline.revision &&
            rebound->baseline.semantic_identity==source.baseline.semantic_identity,"cold migration changed paint");
        auto cold=fill::query_click_members(*rebound,0,bary,5,-1,*f.cancel,Clock::now()+std::chrono::seconds(30),cold_stats);
        require(cold_stats.query.cold_blocks>0,"cold query bypassed actual cold reader");
        require(cold.members->selection.members.size()==selected.members->selection.members.size(),"cold member count");
        for(size_t i=0;i<cold.members->selection.members.size();++i)
            require(cold.members->selection.members[i]==selected.members->selection.members[i],"cold member identity");
        auto forged=source;forged.baseline.archive=std::make_shared<GpuPaintWorkingPageArchive>(*source.baseline.archive);
        require(!forged.rebind_exact_cold(),"matching metadata without exact origin proof reused members");
        fill::ClickQueryStats ignored;
        const auto charged=surface_paint_host_memory().stats().used_bytes;
        f.cancel->store(true);
        rejects([&]{fill::query_click_members(*rebound,0,bary,5,-1,*f.cancel,Clock::now()+std::chrono::seconds(30),ignored);},"cancel ignored");
        f.cancel->store(false);
        rejects([&]{fill::query_click_members(*rebound,0,bary,5,-1,*f.cancel,Clock::now(),ignored);},"absolute deadline reset");
        {
            SurfacePaintHostMemoryScope tiny(1);
            rejects([&]{fill::query_click_members(*rebound,0,bary,5,-1,*f.cancel,Clock::now()+std::chrono::seconds(30),ignored);},"enclosing quota ignored");
            require(tiny.valid && tiny.used_bytes==0,"quota rejection leaked");
        }
        require(surface_paint_host_memory().stats().used_bytes==charged,"rejected queries leaked");
        GpuPaintRegionEdit edit;edit.validated_source_facets=2;edit.cells={{{0,0,0},4}};f.publish(edit);
        require(!rebound->rebind_exact_cold(),"logical edit reused stale members");
        rejects([&]{fill::query_click_members(*rebound,0,bary,5,-1,*f.cancel,Clock::now()+std::chrono::seconds(30),ignored);},"stale query accepted");
        std::cout << "ClickQuery members=" << selected.members->selection.members.size()
            << " hot_ms=" << hot_stats.elapsed_ms << " cold_ms=" << cold_stats.elapsed_ms
            << " cold_blocks=" << cold_stats.query.cold_blocks << '\n';
    }
    require(surface_paint_host_memory().stats().used_bytes==initial,"query/source lifetime leaked");
    std::cout << "Fill click hot/cold exact cells, verified rebind, forged origin, stale edit, cancellation, deadline and quota passed\n";
    return 0;
}catch(const std::exception& failure){std::cerr << failure.what() << '\n';return 1;}
