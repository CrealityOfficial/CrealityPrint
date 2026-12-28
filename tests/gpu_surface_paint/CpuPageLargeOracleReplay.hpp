#pragma once
#include "page_hover/hierarchy/CpuPageLargeOracle.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include <sstream>
namespace Slic3r::GUI::PageHoverTest::cpu_page_large_oracle_replay {
using namespace large_oracle;
struct Fixture {
    std::shared_ptr<TriangleMesh> mesh;
    std::shared_ptr<SurfacePaintFacetTopology> topology=std::make_shared<SurfacePaintFacetTopology>();
    std::shared_ptr<GpuPaintCanonicalPageReceipt> receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
    explicit Fixture(bool leaking=false,bool mixed=false,bool implicit_halo=false) {
        indexed_triangle_set its;its.vertices={{0,0,0},{2,0,0},{0,2,0},{0,-2,0}};
        its.indices={{0,1,2},{1,0,3}};mesh=std::make_shared<TriangleMesh>(its);
        PaintTopologyBuildReport report;
        demand(surface_paint_build_facet_topology(its,*topology,report)==PaintTopologyBuildResult::Success,"large oracle fixture topology");
        SurfacePaintHierarchySnapshot snapshot;
        if(mixed) {
            snapshot.nodes.push_back({surface_paint_root_cell_key(0),SurfacePaintHierarchyNodeKind::Mixed,SurfacePaintState::Invalid});
            for(uint8_t child=0;child<4;++child) {
                SurfacePaintCellKey key;demand(surface_paint_child_cell_key(surface_paint_root_cell_key(0),SurfacePaintChild(child),key),"large oracle mixed fixture key");
                snapshot.nodes.push_back({key,SurfacePaintHierarchyNodeKind::Uniform,SurfacePaintState(child==2?2:4)});
            }
        } else snapshot.nodes.push_back({surface_paint_root_cell_key(0),SurfacePaintHierarchyNodeKind::Uniform,SurfacePaintState(4)});
        if(!implicit_halo)snapshot.nodes.push_back({surface_paint_root_cell_key(1),SurfacePaintHierarchyNodeKind::Uniform,SurfacePaintState(leaking?4:2)});
        SurfacePaintSparseStructuralSnapshotReceipt verified;
        demand(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot,verified),"large oracle fixture current snapshot");
        const auto archive=CanonicalPageSource::create(verified,2u,17u);
        demand(archive&&GpuPaintCanonicalPageReceipt::prepare_store_projection(archive,verified,{1u,1u,1u,0u},verified.identity(),
            2u,SurfacePaintState::Unpainted,*receipt),"large oracle fixture Page receipt");
    }
};
inline nlohmann::json run() {
    static_assert(CpuPageLargeOracle::host_limit_bytes==134217728u);
    static_assert(CpuPageLargeOracle::control_bytes>=112370005u,"actual crop must fit controls without raising total Host cap");
    static_assert(CpuPageLargeOracle::tracked_scratch_bytes>=2670040u,"actual projected scratch must remain admitted");
    static_assert(CpuPageLargeOracle::control_bytes+CpuPageLargeOracle::tracked_scratch_bytes==128ull<<20);
    static_assert(CpuPageLargeOracle::minimum_host_headroom_bytes==32ull<<20,"low-memory floor must not follow the scratch split");
    const auto d=denominator;
    Fixture fixture;
    std::stringstream members("[0,0,0,0]\n"),boundary;
    boundary<<"[0,0,1,0,0,0,"<<d<<",1]\n";
    CpuPageLargeOracle oracle(fixture.mesh,fixture.topology,fixture.receipt,members,boundary,[]{});
    bool unqualified=false;try{oracle.select({.5f,.5f,0},0,-1.f,{});}catch(const std::runtime_error&){unqualified=true;}
    demand(unqualified,"large oracle accepted unqualified crop");
    oracle.prepare({.5f,.5f,0},0,4);
    const auto selected=oracle.select({.5f,.5f,0},0,0.f,TriangleSelector::ClippingPlane({1,0,0,-1}));
    demand(selected.members==std::vector<CpuPageLargeOracle::Key>{{0,0,0,0}},"large oracle clipped seed exception");
    demand(normalize_segments(selected.boundaries)==normalize_segments({Segment{0,0,0,d,0,1}}),"large oracle exact root UV contour");
    demand(oracle.evidence().at("crop_roots")==2,"large oracle omitted topology halo");
    Fixture leaking(true);std::stringstream wrong_members("[0,0,0,0]\n"),wrong_boundary;
    wrong_boundary<<"[0,0,1,0,0,0,"<<d<<",1]\n";
    CpuPageLargeOracle bad(leaking.mesh,leaking.topology,leaking.receipt,wrong_members,wrong_boundary,[]{});
    bool closure=false;try{bad.prepare({.5f,.5f,0},0,4);}catch(const std::runtime_error&){closure=true;}
    demand(closure,"large oracle accepted same-color escape into halo");
    bool callbacks=false;try{require_callback_inventory(2,1,1,0);}catch(const std::runtime_error&){callbacks=true;}
    demand(callbacks,"large oracle accepted omitted current root callback");
    Fixture interleaved(false,true);
    std::stringstream mixed_members("[0,0,0,1]\n[0,1,0,1]\n[0,3,0,1]\n"),mixed_boundary;
    mixed_boundary<<"[0,0,1,0,0,0,"<<d<<",1]\n[0,0,1,"<<-d/2<<",0,0,"<<d/2<<",0]\n";
    CpuPageLargeOracle mixed(interleaved.mesh,interleaved.topology,interleaved.receipt,mixed_members,mixed_boundary,[]{});
    mixed.prepare({.25f,.25f,0},0,4);
    const auto prepare_peak=mixed.evidence().at("host_peak_bytes").get<uint64_t>();
    const auto mixed_answer=mixed.select({.25f,.25f,0},0,-1.f,{});
    demand(mixed_answer.members==std::vector<CpuPageLargeOracle::Key>{{0,0,0,1},{0,1,0,1},{0,3,0,1}},"large oracle two-phase mixed/uniform complete result");
    demand(mixed.evidence().at("projected_roots")==2&&mixed.evidence().at("projected_nodes")==6,
        "large oracle two-phase mixed/uniform callback inventory");
    demand(mixed.evidence().at("host_peak_bytes").get<uint64_t>()>=prepare_peak,"large oracle selection erased preparation peak");
    Fixture implicit(false,true,true);
    std::stringstream implicit_members("[0,0,0,1]\n[0,1,0,1]\n[0,3,0,1]\n"),implicit_boundary;
    implicit_boundary<<"[0,0,1,0,0,0,"<<d<<",1]\n[0,0,1,"<<-d/2<<",0,0,"<<d/2<<",0]\n";
    CpuPageLargeOracle implicit_oracle(implicit.mesh,implicit.topology,implicit.receipt,implicit_members,implicit_boundary,[]{});
    implicit_oracle.prepare({.25f,.25f,0},0,4);
    demand(implicit_oracle.evidence().at("selector_triangle_capacity_before_decode")==9&&
        implicit_oracle.evidence().at("selector_triangle_capacity_after_decode")==9,
        "large oracle implicit halo caused unadmitted selector capacity growth");
    Fixture malformed;malformed.mesh->its.vertices[0].x()=std::numeric_limits<float>::quiet_NaN();
    std::stringstream malformed_members("[0,0,0,0]\n"),malformed_boundary;
    malformed_boundary<<"[0,0,1,0,0,0,"<<d<<",1]\n";
    CpuPageLargeOracle malformed_oracle(malformed.mesh,malformed.topology,malformed.receipt,malformed_members,malformed_boundary,[]{});
    bool rejected_source=false;try{malformed_oracle.prepare({.5f,.5f,0},0,4);}catch(const std::runtime_error&){rejected_source=true;}
    demand(rejected_source,"large oracle accepted malformed source vertex");
    return {{"closed_crop_and_halo",true},{"unqualified_crop_rejected",true},{"same_color_escape_rejected",true},
        {"incomplete_callbacks_rejected",true},{"symbolic_root_uv_boundary_equal",true},{"clipped_seed_exception",true},
        {"mixed_uniform_two_phase_inventory",true},{"lifetime_peak_retained",true},{"malformed_source_rejected",true},
        {"implicit_halo_selector_capacity_unchanged",true},{"actual_crop_layout_within_128MiB",true}};
}
}
