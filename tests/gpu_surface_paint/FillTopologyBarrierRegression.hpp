#pragma once
#include "libslic3r/SurfacePaint/SurfacePaintReachability.hpp"

// End-to-end Page adapters, not a synthetic Source: topology comes from the
// production builder and the brush traversal supplies an independent oracle.
namespace topology_barrier_regression {
enum class Shape { Boundary, NonManifold, Duplicate, Opposite, Degenerate, Winding };

inline void geometry(Fixture& f,Shape shape)
{
    f.mesh->its.vertices={{0,0,0},{1,0,0},{0,1,0},{1,1,0},{.5f,-1,0},{.5f,0,1},{-1,.5f,0}};
    f.mesh->its.indices={{0,1,2},{1,3,2},{0,2,6}};
    switch(shape) {
    case Shape::NonManifold:f.mesh->its.indices.push_back({1,0,4});f.mesh->its.indices.push_back({0,1,5});break;
    case Shape::Duplicate:f.mesh->its.indices.push_back({1,3,2});break;
    case Shape::Opposite:f.mesh->its.indices.push_back({2,3,1});break;
    case Shape::Degenerate:f.mesh->its.indices.push_back({0,0,1});break;
    case Shape::Winding:f.mesh->its.indices[1]={1,2,3};break;
    case Shape::Boundary:break;
    }
    PaintTopologyBuildReport report;
    require(surface_paint_build_facet_topology(f.mesh->its,*f.topology,report)==PaintTopologyBuildResult::Success,
        "barrier fixture topology");
    if(shape==Shape::NonManifold)require(report.non_manifold_edge_count==1,"missing non-manifold edge");
    if(shape==Shape::Duplicate)require(report.duplicate_face_group_count==1,"missing duplicate face");
    if(shape==Shape::Opposite)require(report.opposite_face_pair_count==1,"missing opposite face");
    if(shape==Shape::Degenerate)require(report.degenerate_face_count==1,"missing degenerate face");
    if(shape==Shape::Winding)require(report.inconsistent_winding_edge_count==1,"missing winding seam");
}
inline void uniform_baseline(Fixture& f)
{
    auto origin=CanonicalPageSource::create_default(uint32_t(f.topology->facet_count()),SurfacePaintState(1));
    GpuPaintCanonicalStoreShadowReport report;
    require(f.owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(origin,{1,1,1,0}),8,report)==
        GpuPaintCanonicalStoreShadowStatus::Seeded,"barrier fixture baseline");
}
template<class Members> auto sorted_keys(const Members& members)
{
    std::vector<cpu::Key> keys;for(const auto& key:members)keys.push_back(key);
    std::sort(keys.begin(),keys.end());return keys;
}
inline auto hover(const std::shared_ptr<cpu::RegionSession>& session,uint32_t root,
    std::array<float,3> bary,bool direct)
{
    cpu::RegionSession::Request request;request.root[0]=root;request.bary=bary;
    request.predicates=direct;request.compact_render_contours=true;
    const auto id=session->submit(request);const auto deadline=Clock::now()+std::chrono::seconds(10);
    auto lease=session->poll(id);
    while(!lease && Clock::now()<deadline){std::this_thread::sleep_for(std::chrono::milliseconds(1));lease=session->poll(id);}
    require(bool(lease),"barrier hover deadline");
    require(lease->result().complete,lease->result().error.data());
    require(lease->result().direct_used==direct,"barrier hover used the wrong query route");
    return std::move(*lease);
}
inline void compare_hover_click(Fixture& f,uint32_t root,std::array<float,3> bary,
    const std::shared_ptr<cpu::RegionSession>& fast,const std::shared_ptr<cpu::RegionSession>& precise)
{
    auto a=hover(fast,root,bary,true),b=hover(precise,root,bary,false);
    const auto& direct=a.result().selected;const auto& fallback=b.result().selected;
    require(sorted_keys(direct.members)==sorted_keys(fallback.members),"barrier hover membership differs by route");
    require(direct.contours==fallback.contours,"barrier hover contours differ by route");
    fill::ClickQueryStats stats;auto source=f.source();
    const auto click=fill::query_click_members(source,root,bary,9,-1,*f.cancel,Clock::now()+std::chrono::seconds(10),stats);
    require(!stats.exact_fallback && sorted_keys(click.members->selection.members)==sorted_keys(direct.members),
        "barrier click disagrees with hover");
    cpu::PageSource page(*source.owner,*source.topology);
    const auto hit=cpu::page_hit(page,root,bary);
    auto exact=fill::exact_click_members(page,hit,*f.mesh,-1);
    require(sorted_keys(exact.members)==sorted_keys(direct.members),"barrier exact click disagrees with hover");
    SurfacePaintHostMemoryScope scope(cpu::kFillHostLimitBytes);
    cpu::FillMembers::Admission retained(scope,*click.members);
    const auto edit=cpu::make_fill_region(click.members->selection,click.material,9,uint32_t(f.topology->facet_count()),
        source.baseline.revision,scope.used_bytes,[]{});
    std::vector<cpu::Key> cells;
    for(size_t i=0;i<edit->cell_count();++i) {
        const auto cell=edit->cell_at(i);require(cell.target==9,"barrier fill target");
        cells.push_back({cell.key.facet_id,uint32_t(cell.key.child_path),uint32_t(cell.key.child_path>>32u),cell.key.level});
    }
    std::sort(cells.begin(),cells.end());
    require(cells==sorted_keys(direct.members),"actual fill cells differ from highlighted membership");
}
inline void uniform_components()
{
    for(Shape shape:{Shape::Boundary,Shape::NonManifold,Shape::Duplicate,Shape::Opposite,Shape::Degenerate,Shape::Winding}) {
        Fixture f(false);geometry(f,shape);uniform_baseline(f);
        auto source=f.source();auto fast=hover_session(f),precise=hover_session(f,false);
        for(uint32_t seed=0;seed<f.topology->facet_count();++seed) {
            PaintBrushFootprint brush;brush.primitive=PaintBrushPrimitive::Sphere;brush.radius_world=100.f;
            std::vector<uint32_t> reached;PaintFacetReachabilityReport report;
            require(surface_paint_facet_reachability_result_publishes_region(paint_reference_facet_region_grow(
                f.mesh->its,*f.topology,seed,brush,{}, {},reached,report)),"brush barrier oracle refused");
            fill::DirectPageArchiveQuery input(source,-1,{},false);cpu::direct::Stats stats;
            const auto selected=cpu::direct::query(input,{seed,0,0,0},1,*f.cancel,stats);
            std::vector<cpu::Key> expected;for(uint32_t root:reached)expected.push_back({root,0,0,0});
            require(sorted_keys(selected.members)==expected,"fill crossed a brush barrier or dropped a reachable neighbor");
            if(shape==Shape::NonManifold && seed==0)
                require(reached==std::vector<uint32_t>{0,1,2},"local barrier blocked the entire seed component");
            compare_hover_click(f,seed,{1.f/3,1.f/3,1.f/3},fast,precise);
        }
        fast->shutdown();precise->shutdown();
    }
}
inline void color_boundary_and_publication()
{
    Fixture f(false);geometry(f,Shape::NonManifold);uniform_baseline(f);
    GpuPaintRegionEdit paint;paint.validated_source_facets=5;paint.cells={{{1,0,0},2}};f.publish(paint);
    auto fast=hover_session(f),precise=hover_session(f,false);
    compare_hover_click(f,0,{.3f,.3f,.4f},fast,precise);
    auto lease=hover(fast,0,{.3f,.3f,.4f},true);
    const auto& selection=lease.result().selected;
    require(selection.contours.size()==1 && selection.contours[0][0]==0,"valid color boundary lost its highlight");
    require(sorted_keys(selection.members)==std::vector<cpu::Key>{{0,0,0,0},{2,0,0,0}},
        "color boundary or non-manifold barrier was crossed");
    lease={};fast->shutdown();precise->shutdown();
    auto source=f.source();fill::ClickQueryStats stats;
    const auto click=fill::query_click_members(source,0,{.3f,.3f,.4f},9,-1,*f.cancel,Clock::now()+std::chrono::seconds(10),stats);
    {
        SurfacePaintHostMemoryScope scope(cpu::kFillHostLimitBytes);
        cpu::FillMembers::Admission retained(scope,*click.members);
        auto edit=cpu::make_fill_region(click.members->selection,click.material,9,5,source.baseline.revision,scope.used_bytes,[]{});
        f.publish(*edit);
    }
    auto current=f.source();cpu::PageSource page(*current.owner,*current.topology);
    for(uint32_t root=0;root<5;++root)
        require(cpu::page_hit(page,root,{.3f,.3f,.4f}).material==(root==0 || root==2?9u:root==1?2u:1u),
            "published fill changed a color/barrier-excluded facet");
}
inline void adaptive_components()
{
    Fixture f(false);geometry(f,Shape::NonManifold);
    TriangleSelector::TriangleSplittingData wire;
    const auto put=[&](unsigned n){for(unsigned i=0;i<4;++i)wire.bitstream.push_back((n>>i)&1u);};
    wire.triangles_to_split.emplace_back(0,0);for(unsigned n:{1u,4u,8u})put(n);
    wire.triangles_to_split.emplace_back(1,int(wire.bitstream.size()));for(unsigned n:{6u,4u,8u,4u})put(n);
    for(unsigned root=2;root<5;++root){wire.triangles_to_split.emplace_back(root,int(wire.bitstream.size()));put(4);}
    wire.used_states[1]=wire.used_states[2]=true;
    TriangleSelector selector(*f.mesh);selector.deserialize(wire,false);seed_native(f,wire);
    auto fast=hover_session(f),precise=hover_session(f,false);
    for(const auto& leaf:native_leaves(selector,2)) {
        compare_hover_click(f,leaf.key[0],leaf.bary,fast,precise);
        auto lease=hover(fast,leaf.key[0],leaf.bary,true);
        require(!lease.result().selected.contours.empty(),"adaptive color boundary lost its highlight");
        for(const auto& key:lease.result().selected.members)require(key[0]<3,"adaptive fill crossed non-manifold seam");
    }
    fast->shutdown();precise->shutdown();
}
template<class Action> void hard_rejects(Action&& action)
{
    try {action();}
    catch(const cpu::direct::Unsupported&){throw std::runtime_error("corrupt topology was downgraded to fallback");}
    catch(const std::exception&){return;}
    throw std::runtime_error("corrupt topology was accepted as a local barrier");
}
inline void corrupt_adjacency()
{
    using Flag=PaintFacetEdgeFlag;
    const auto mask=surface_paint_facet_edge_flag_mask;
    for(unsigned fault=0;fault<14;++fault) {
        Fixture f(false);geometry(f,Shape::Boundary);uniform_baseline(f);
        // Mutate only this test-owned topology, before creating any query reader.
        auto& record=const_cast<PaintFacetEdgeRecord&>(*f.topology->edge(0,1));
        auto& reverse=const_cast<PaintFacetEdgeRecord&>(*f.topology->edge(1,2));
        switch(fault) {
        case 0:record.neighbor_facet=99;break;
        case 1:record.neighbor_edge=3;break;
        case 2:record.neighbor_facet=kSurfacePaintInvalidFacet;break;
        case 3:record.neighbor_facet=0;break;
        case 4:reverse.neighbor_edge=0;break;
        case 5:reverse.orientation_flip=false;break;
        case 6:record.manifold_flags|=0x8000;break;
        case 7:record.manifold_flags=0;break;
        case 8:record.manifold_flags|=mask(Flag::NonManifold);break;
        case 9:record.manifold_flags=mask(Flag::Boundary);break; // stale neighbor behind a barrier
        case 10:record={};record.manifold_flags=mask(Flag::NonManifold);record.orientation_flip=true;break;
        case 11:reverse={};reverse.manifold_flags=mask(Flag::Boundary);break;
        case 12:record={};record.manifold_flags=mask(Flag::Boundary)|mask(Flag::NonManifold);break;
        case 13:record={};record.manifold_flags=mask(Flag::InconsistentWinding);break;
        }
        const auto source=f.source();const auto before=f.owner->current_page_baseline();
        const auto charged=surface_paint_host_memory().stats().used_bytes;
        {
            fill::DirectPageArchiveQuery input(source,-1,{},false);cpu::direct::Stats stats;
            hard_rejects([&]{cpu::direct::query(input,{0,0,0,0},1,*f.cancel,stats);});
            cpu::PageSource page(*source.owner,*source.topology);
            hard_rejects([&]{cpu::select(page,{0,0,0,0},1);});
            fill::ClickQueryStats click_stats;
            hard_rejects([&]{fill::query_click_members(source,0,{.3f,.3f,.4f},9,-1,*f.cancel,
                Clock::now()+std::chrono::seconds(10),click_stats);});
            require(!click_stats.exact_fallback,"corrupt topology entered click fallback");
        }
        require(f.owner->current_page_baseline().archive==before.archive,"rejected query changed paint authority");
        require(surface_paint_host_memory().stats().used_bytes==charged,"rejected topology query leaked");
    }
    Fixture f(false);geometry(f,Shape::Boundary);uniform_baseline(f);auto source=f.source();
    fill::DirectPageArchiveQuery input(source,-1,{},false);cpu::PageSource page(*source.owner,*source.topology);
    for(const auto& key:std::vector<std::array<uint32_t,2>>{{3,0},{0,3},{0,256}}) {
        hard_rejects([&]{input.neighbor(key[0],key[1]);});
        hard_rejects([&]{page.neighbor(key[0],key[1]);});
    }
}
inline void run()
{
    uniform_components();color_boundary_and_publication();adaptive_components();corrupt_adjacency();
    std::cout<<"Topology barriers: brush/hover/click agreement, adaptive contours, publication and corrupt adjacency rejection passed\n";
}
}
