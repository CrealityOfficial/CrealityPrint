#pragma once
// Included inside the native replay namespace after SparsePageOracle.
namespace cpu_page_predicate_replay {
using Key=sparse_page::Key;
struct Input {
    TriangleMesh mesh;
    SurfacePaintFacetTopology topology;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    TriangleSelector::TriangleSplittingData compatible;
    std::vector<ColorRGBA> palette=std::vector<ColorRGBA>(8u,ColorRGBA{0.f,1.f,0.f,1.f});
    Input(TriangleMesh geometry,const SurfacePaintHierarchySnapshot& snapshot):mesh(std::move(geometry)) {
        PaintTopologyBuildReport topology_report;
        require(surface_paint_build_facet_topology(mesh.its,topology,topology_report)==PaintTopologyBuildResult::Success,
            "predicate fixture production topology");
        SurfacePaintSparseStructuralSnapshotReceipt verified;
        require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot,verified),"predicate fixture canonical receipt");
        const SurfacePaintRevision revision{1u,1u,1u,0u};
        const auto archive=CanonicalPageSource::create(verified,uint32_t(mesh.its.indices.size()),17u);
        auto projection=std::make_shared<GpuPaintCanonicalPageReceipt>();
        require(archive&&GpuPaintCanonicalPageReceipt::prepare_store_projection(archive,verified,revision,verified.identity(),
            uint32_t(mesh.its.indices.size()),snapshot.default_state,*projection),"predicate fixture production Page receipt");
        receipt=projection;owner=std::make_shared<GpuPaintCanonicalStoreOwner>();
        GpuPaintCanonicalStoreShadowReport report;
        require(owner->seed_store_projection(receipt,revision,verified.identity(),verified.hierarchy_shared(),8u,report)==
            GpuPaintCanonicalStoreShadowStatus::Seeded,"predicate fixture production owner");
        materialize();qualify_partition(snapshot);
    }
    void materialize() {
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
        SurfacePaintSparseStructuralIdentity identity;GpuPaintPageCompatibilityArtifactReport report;
        require(receipt->materialize_compatibility_data(SurfacePaintCompatibilityBudget::unlimited(),encoded,identity,report)&&
            encoded&&encoded->valid(),"predicate production compatibility materialization");
        compatible=encoded->data();
    }
    void qualify_partition(const SurfacePaintHierarchySnapshot& snapshot) const {
        SparsePageOracle probe(mesh,palette);probe.deserialize(compatible,true);
        const auto partition=probe.compatible_partition();
        SurfacePaintHostVector<Key> actual,expected;
        sparse_page::GeometryPredicate geometry(mesh,-1.f,{},false);
        for(const auto& leaf:partition) {
            actual.push_back(leaf.first);const auto vertices=geometry.leaf_vertices(leaf.first);
            for(size_t i=0;i<3u;++i)require(vertices[i]==leaf.second[i],"production compatible float leaf vertices differ");
        }
        for(const auto& node:snapshot.nodes)if(node.kind==SurfacePaintHierarchyNodeKind::Uniform)
            expected.push_back({node.key.facet_id,uint32_t(node.key.child_path),uint32_t(node.key.child_path>>32),node.key.level});
        std::sort(actual.begin(),actual.end());std::sort(expected.begin(),expected.end());
        require(actual==expected,"production compatible leaf partition differs from canonical input");
    }
};
SurfacePaintHierarchySnapshot states(std::initializer_list<uint32_t> materials,bool split_first=false) {
    SurfacePaintHierarchySnapshot snapshot;uint32_t root=0;
    for(const auto material:materials) {
        if(root==0u&&split_first) {
            snapshot.nodes.push_back({{root,0u,0u},SurfacePaintHierarchyNodeKind::Mixed,SurfacePaintState::Invalid});
            for(uint32_t child=0;child<4u;++child)
                snapshot.nodes.push_back({{root,1u,child},SurfacePaintHierarchyNodeKind::Uniform,SurfacePaintState(child==2u?2u:material)});
        } else snapshot.nodes.push_back({{root,0u,0u},SurfacePaintHierarchyNodeKind::Uniform,SurfacePaintState(material)});
        ++root;
    }
    return snapshot;
}
TriangleMesh pair(bool negative=false,bool critical=false) {
    indexed_triangle_set mesh;mesh.vertices={{0,0,0},{2,0,0},{0,2,0},
        critical?Vec3f(0,-31814,31823):negative?Vec3f(0,2,2):Vec3f(0,-2,2)};
    mesh.indices={{0,1,2},{1,0,3}};return TriangleMesh(mesh);
}
TriangleMesh chain() {
    indexed_triangle_set mesh;mesh.vertices={{0,0,0},{2,0,0},{0,2,0},{2,2,2},{0,4,4}};
    mesh.indices={{0,1,2},{2,1,3},{2,3,4}};return TriangleMesh(mesh);
}
TriangleMesh ring() {
    indexed_triangle_set mesh;mesh.vertices={{0,0,0},{2,0,0},{0,2,0},{-2,-2,2}};
    mesh.indices={{0,1,2},{0,2,3},{0,3,1}};return TriangleMesh(mesh);
}
void compare(Input& input,const char* name,const Key& seed,float angle,std::array<float,4> plane,
             bool clip_active,nlohmann::json& cases) {
    const auto before=input.owner->current_page_baseline();
    sparse_page::Selection selected;
    {
        SurfacePaintHostMemoryScope scope(sparse_page::PageSource::host_limit_bytes);
        {
            sparse_page::PageSource source(*input.owner,input.topology,nullptr,nullptr,nullptr,32u,256u,true,1u);
            sparse_page::GeometryPredicate predicate(input.mesh,angle,plane,clip_active);
            selected=sparse_page::select(source,seed,4u,&predicate);source.check();
        }
        require(scope.valid,"predicate fixture Host ownership");scope.close();
    }
    SparsePageOracle oracle(input.mesh,input.palette);oracle.deserialize(input.compatible,true);
    const auto clipping=clip_active?TriangleSelector::ClippingPlane({plane[0],plane[1],plane[2],-plane[3]}):TriangleSelector::ClippingPlane{};
    oracle.compare(selected,seed,angle,clipping);
    require(input.owner->current_page_baseline().receipt==before.receipt,"predicate selection mutated Page authority");
    cases.push_back({{"name",name},{"members",selected.members.size()},{"raw_boundaries",selected.boundaries.size()},
        {"seed",seed},{"angle",angle},{"plane",plane},{"clip_active",clip_active},{"compatible_partition_qualified",true},
        {"complete_members_equal",true},{"normalized_boundaries_equal",true}});
}
void redundant_physical_split(Input& input) {
    const auto before=input.owner->current_page_baseline();const auto original=input.receipt;
    const auto slot=before.archive->source_page_capacity+before.archive->page_capacity();
    GpuPaintArchivePage page{};
    for(uint32_t child=0;child<4u;++child) {
        const GpuPaintArchiveNode node{4u,1u,UINT32_MAX,0u};std::copy(node.begin(),node.end(),page.begin()+child*4u);
    }
    page[16]=UINT32_MAX;page[17]=1u;page[18]=3u;
    const auto archive=GpuPaintWorkingPageArchive::prepare(before.archive,uint32_t(input.mesh.its.indices.size()),
        before.archive->source_page_capacity,{{slot,{0u},{{255u,3u,slot,1u}},{page}}});
    require(archive&&archive->root(0u)&&(archive->root(0u)->node[1]&7u)==3u,
        "redundant physical fixture must retain a real Mixed Page");
    const SurfacePaintRevision revision{1u,1u,2u,1u};
    auto shadow=std::make_shared<GpuPaintCanonicalPageReceipt>();const auto& store=original->store_receipt();
    require(GpuPaintCanonicalPageReceipt::prepare_terminal_working_shadow(archive,store,revision,store.identity(),
        uint32_t(input.mesh.its.indices.size()),store.snapshot().default_state,1u,1u,GpuPaintCanonicalPageAuthorityOperation::Brush,*shadow),
        "redundant physical Page must have production canonical comparison proof");
    GpuPaintCanonicalStoreShadowReport report;
    const auto rejected=input.owner->publish_terminal_shadow(shadow,revision,store.identity(),store.hierarchy_shared(),8u,report);
    std::cout<<"PredicateShadowPublication "<<nlohmann::json{{"attempt","nontransactional_revision_advance"},
        {"status",uint32_t(rejected)},{"owner_commit_revision",before.revision.commit_revision},
        {"target_commit_revision",revision.commit_revision},{"authority_requested",report.authority_requested},
        {"canonical_shadow_matches",shadow->canonical_shadow_matches_store()}}.dump()<<std::endl;
    require(rejected==GpuPaintCanonicalStoreShadowStatus::Stale&&
        input.owner->current_page_baseline().receipt==before.receipt,
        "nontransactional Page shadow advance must reject and preserve current authority");
    // This fixture changes only the physical representation of an unchanged
    // logical value. Seed the independently published target revision first,
    // then use production's same-revision representation upgrade, as the
    // renderer-reference fixture does. Never disable Page authority admission.
    auto projection=std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_store_projection(original->archive(),store,revision,store.identity(),
        uint32_t(input.mesh.its.indices.size()),store.snapshot().default_state,*projection),
        "redundant target revision canonical Page projection");
    auto target=std::make_shared<GpuPaintCanonicalStoreOwner>();
    require(target->seed_store_projection(projection,revision,store.identity(),store.hierarchy_shared(),8u,report)==
        GpuPaintCanonicalStoreShadowStatus::Seeded,"redundant target revision independent Store seed");
    const auto upgraded=target->publish_terminal_shadow(shadow,revision,store.identity(),store.hierarchy_shared(),8u,report);
    std::cout<<"PredicateShadowPublication "<<nlohmann::json{{"attempt","same_revision_representation_upgrade"},
        {"status",uint32_t(upgraded)},{"target_commit_revision",revision.commit_revision},
        {"authority_requested",report.authority_requested},{"page_authority_active",report.page_authority_active}}.dump()<<std::endl;
    require(upgraded==GpuPaintCanonicalStoreShadowStatus::RepresentationUpgraded&&target->page_authority_active()&&
        target->current_page_baseline().receipt==shadow&&target->current_page_baseline().archive->root(0u)&&
        (target->current_page_baseline().archive->root(0u)->node[1]&7u)==3u,
        "redundant physical Page requires proved eligible same-revision representation upgrade");
    input.owner=std::move(target);input.receipt=shadow;input.materialize();input.qualify_partition(store.snapshot());
}
uint64_t float_midpoint_clipping() {
    auto mesh=pair();mesh.its.vertices={{100000.f,0,0},{100000.0234375f,0,0},{100000.f,.03125f,0},{100000.f,-.03125f,.03125f}};
    SurfacePaintHierarchySnapshot snapshot;SurfacePaintHostVector<SurfacePaintHierarchyNodeSnapshot> nodes;
    nodes.push_back({{0u,0u,0u},SurfacePaintHierarchyNodeKind::Mixed,SurfacePaintState::Invalid});
    for(uint32_t child=0;child<4u;++child)
        nodes.push_back({{0u,1u,child},child==0u?SurfacePaintHierarchyNodeKind::Mixed:SurfacePaintHierarchyNodeKind::Uniform,
            child==0u?SurfacePaintState::Invalid:SurfacePaintState(child==2u?2u:4u)});
    for(uint32_t child=0;child<4u;++child)
        nodes.push_back({{0u,2u,uint64_t(child)<<2u},SurfacePaintHierarchyNodeKind::Uniform,SurfacePaintState(child==2u?2u:4u)});
    nodes.push_back({{1u,0u,0u},SurfacePaintHierarchyNodeKind::Uniform,SurfacePaintState(4u)});
    std::sort(nodes.begin(),nodes.end(),[](const auto& a,const auto& b){return a.key<b.key;});snapshot.nodes.assign(nodes.begin(),nodes.end());
    Input input(std::move(mesh),snapshot);SparsePageOracle oracle(input.mesh,input.palette);oracle.deserialize(input.compatible,true);
    const auto leaves=oracle.compatible_partition();uint64_t checks=0;
    for(const auto& leaf:leaves)for(const auto& vertex:leaf.second)
        for(const auto offset:{std::nextafter(vertex.x(),-INFINITY),vertex.x(),std::nextafter(vertex.x(),INFINITY)}) {
            sparse_page::GeometryPredicate predicate(input.mesh,-1.f,{1,0,0,-offset},true);
            const TriangleSelector::ClippingPlane clipping({1,0,0,offset});
            require(predicate.admissible(leaf.first)==!oracle.compatibility_clipped(leaf.first,clipping),
                "recursive float midpoint clipping differs at production vertex/nextafter plane");++checks;
        }
    require(checks>0u,"float midpoint clipping regression did not run");return checks;
}
void scalar_checks() {
    auto mesh=pair();mesh.its.indices.resize(65u,mesh.its.indices[0]);mesh.its.indices[64u]={1,0,3};
    sparse_page::GeometryPredicate collision(mesh,0.f,{},false);
    require(collision.max_canonical_depth()==kSurfacePaintMaxLevel&&collision.max_physical_depth()==30u,
        "geometry predicate must retain production canonical/physical compatibility depth caps");
    require(!collision.cross(0u,64u)&&!collision.cross(64u,0u),"predicate normal cache collision changed comparison");
    sparse_page::GeometryPredicate clipped(mesh,-1.f,{1,0,0,-1.5f},true);
    require(!clipped.admissible({0u,0u,0u,0u}),"predicate used all-vertex or centroid clipping");
    sparse_page::GeometryPredicate tangent(mesh,-1.f,{1,0,0,-2.f},true);
    require(tangent.admissible({0u,0u,0u,0u}),"predicate clipped a plane-tangent vertex");
    for(const auto angle:{std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::infinity()}) {
        bool rejected=false;try{sparse_page::GeometryPredicate invalid(mesh,angle,{},false);}catch(const std::runtime_error&){rejected=true;}
        require(rejected,"predicate accepted a nonfinite angle");
    }
    bool rejected=false;try{sparse_page::GeometryPredicate invalid(mesh,30.f,{NAN,0,0,0},true);}catch(const std::runtime_error&){rejected=true;}
    require(rejected,"predicate accepted a nonfinite plane");
}
nlohmann::json run() {
    scalar_checks();const auto midpoint_checks=float_midpoint_clipping();
    nlohmann::json cases=nlohmann::json::array();
    Input ordinary(pair(),states({4,4}));
    for(const auto& setting:std::array<std::pair<const char*,float>,6>{{{"same_color",-1.f},{"angle0",0.f},
        {"angle44",44.f},{"angle45",45.f},{"angle46",46.f},{"angle90",90.f}}})
        compare(ordinary,setting.first,{0,0,0,0},setting.second,{},false,cases);
    Input negative(pair(true),states({4,4}));compare(negative,"negative_dot_at90",{0,0,0,0},90.f,{},false,cases);
    Input epsilon(pair(false,true),states({4,4}));compare(epsilon,"float_epsilon45",{0,0,0,0},45.f,{},false,cases);
    Input linked(chain(),states({4,4,4}));compare(linked,"neighbor_not_seed_normal",{0,0,0,0},60.f,{},false,cases);
    Input loop(ring(),states({4,4,4}));compare(loop,"blocked_edge_reached_by_loop",{0,0,0,0},50.f,{},false,cases);
    Input material(ring(),states({4,2,4}));compare(material,"edge_preserves_seed_material",{0,0,0,0},90.f,{},false,cases);
    Input flat(connected_fill_mesh(),states({4,4,2}));
    compare(flat,"one_vertex_clipped_rejects_neighbor",{0,0,0,0},-1.f,{1,0,0,-1.5f},true,cases);
    compare(flat,"clipped_seed_reaches_unclipped_neighbor",{0,0,0,0},-1.f,{-1,-1,0,1},true,cases);
    compare(flat,"plane_tangent_included",{0,0,0,0},-1.f,{1,0,0,-2.f},true,cases);
    compare(flat,"zero_plane",{0,0,0,0},-1.f,{},true,cases);
    compare(flat,"plane_nextafter_inside",{0,0,0,0},-1.f,{1,0,0,-std::nextafter(2.f,INFINITY)},true,cases);
    compare(flat,"plane_nextafter_outside",{0,0,0,0},-1.f,{1,0,0,-std::nextafter(2.f,-INFINITY)},true,cases);
    Input split(connected_fill_mesh(),states({4,4,2},true));
    for(const auto clip:{std::array<float,4>{1,0,0,-1.5f},{-1,-1,0,1},{0,1,0,-.5f}}) {
        compare(split,"coarse_fine_clip",{0,0,0,1},30.f,clip,true,cases);
        compare(split,"coarse_seed_fine_neighbor",{1,0,0,0},90.f,clip,true,cases);
    }
    Input redundant(pair(),states({4,4}));redundant_physical_split(redundant);
    compare(redundant,"redundant_physical_compatible_uniform",{0,0,0,0},-1.f,{1,0,0,-1.5f},true,cases);
    return {{"cases",cases},{"all_passed",true},{"float_midpoint_plane_checks",midpoint_checks},{"origin","production Page compatibility -> original TriangleSelector bucket/contour"}};
}
} // namespace cpu_page_predicate_replay
