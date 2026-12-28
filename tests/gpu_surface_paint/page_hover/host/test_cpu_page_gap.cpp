#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuSparseCore.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageGap.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/PageGapTopology.hpp"
#include <iostream>
#include <thread>
#include <chrono>
#include <tuple>
#include "page_gap_contact_reference.hpp"

using namespace Slic3r;
namespace page = Slic3r::GUI::PageFill::cpu_sparse;
void require(bool value, const char* reason) { if (!value) throw std::runtime_error(reason); }
template<class Action> void rejects(Action&& action, const char* reason) {
    bool caught = false; try { action(); } catch (const std::exception&) { caught = true; }
    require(caught, reason);
}
struct Input final : page::Source {
    TriangleMesh mesh;
    std::vector<uint32_t> roots;
    std::vector<std::array<uint32_t, 4>> groups;
    std::vector<std::array<page::Link, 3>> links;
    uint64_t resets = 0, operations = 0;
    bool stale = false, pressure = false;
    uint32_t facets() const override { return uint32_t(roots.size()); }
    uint32_t group_count() const override { return uint32_t(groups.size()); }
    uint32_t root_token(uint32_t root) override { check(); return roots.at(root); }
    std::array<uint32_t,4> children(uint32_t group) override { check(); return groups.at(group); }
    page::Link neighbor(uint32_t root, uint32_t edge) override { check(); return links.at(root).at(edge); }
    void check() override { ++operations; require(!stale, "stale Gap source"); require(!pressure, "Gap low memory"); }
    void reset_tokens() override { ++resets; check(); }
    void pair(uint32_t a, uint32_t ae, uint32_t b, uint32_t be, bool flip = true) {
        links.at(a).at(ae) = {b, uint8_t(be), flip}; links.at(b).at(be) = {a, uint8_t(ae), flip};
    }
    void strip(uint32_t squares, uint32_t material = 4u) {
        for (uint32_t x = 0; x <= squares; ++x) {
            mesh.its.vertices.emplace_back(float(x), 0.f, 0.f);
            mesh.its.vertices.emplace_back(float(x), 1.f, 0.f);
        }
        for (uint32_t x = 0; x < squares; ++x) {
            const int a = int(2u*x), b = a+2, c = a+1, d = a+3;
            mesh.its.indices.emplace_back(a,b,c); mesh.its.indices.emplace_back(b,d,c);
        }
        roots.assign(squares*2u, material); links.resize(roots.size());
        for (uint32_t x = 0; x < squares; ++x) {
            pair(2u*x,1u,2u*x+1u,2u);
            if (x+1u < squares) pair(2u*x+1u,0u,2u*x+2u,2u);
        }
    }
};
void semantic_cases() {
    Input input; input.strip(1); input.roots = {0u,4u};
    SurfacePaintHostMemoryScope scope(128ull<<20);
    auto analysis = page::analyze_gaps(input, input.mesh, []{});
    require(analysis->stats.scanned_roots == 2u && analysis->components.size() == 2u &&
        analysis->members.size() == 2u && analysis->accounted_bytes() > 0u,
        "Gap did not classify all states, including zero");
    SurfacePaintRevision revision; revision.mesh_revision = 7; revision.commit_revision = 9;
    auto strict = page::make_gap_region(*analysis, .5f, revision, []{});
    require(strict->cells.empty(), "Gap threshold is not strict float(area) < threshold");
    auto result = page::make_gap_region(*analysis, .6f, revision, []{});
    require(result->cells.size() == 2u && result->cells[0].target == 4u && result->cells[1].target == 0u,
        "Gap did not exchange neighboring colors from one immutable snapshot");
    require(result->base_revision.mesh_revision == 7u && result->base_revision.commit_revision == 9u,
        "Gap lost the frozen revision");
    require(page::make_gap_region(*analysis, 0.f, revision, []{})->cells.empty(), "Gap zero threshold changed paint");
    rejects([&] { page::make_gap_region(*analysis, 5.1f, revision, []{}); }, "Gap accepted unsupported threshold");
    rejects([&] { page::make_gap_region(*analysis, -1.f, revision, []{}); }, "Gap accepted negative threshold");
    input.roots = {4u,4u};
    auto isolated = page::analyze_gaps(input, input.mesh, []{});
    require(isolated->components.empty(), "Gap invented a replacement color on an isolated component");
    input.roots = {0x80000000u,4u}; input.groups = {{4u,2u,0u,4u}};
    auto split = page::analyze_gaps(input, input.mesh, []{});
    auto split_result = page::make_gap_region(*split, 5.f, revision, []{});
    require(split->stats.leaves == 5u && split_result->cells.size() == 5u,
        "Gap collapsed physical leaves or lost T-junction contacts");
    for (const auto& cell : split_result->cells)
        if (cell.key.facet_id == 1u || cell.key.child_path == 0u || cell.key.child_path == 3u)
            require(cell.target == 0u, "Gap chose a non-minimum neighboring material");
    require(input.resets > 0u, "Gap retained Page tokens for its entire global scan");
    input.links[1][2] = {};
    rejects([&] { page::analyze_gaps(input, input.mesh, []{}); }, "Gap accepted nonreciprocal topology");
    Input point; point.strip(1); point.roots={0x80000000u,0u}; point.groups={{4u,4u,0u,0u}};
    auto separate=page::analyze_gaps(point,point.mesh,[]{});
    size_t isolated_fours=0u;
    for(const auto& c:separate->components)if(c.target==0u && c.count==1u && c.area==.125f)++isolated_fours;
    require(isolated_fours==2u,"Gap connected same-color leaves sharing only a vertex");
}
void physical_area_cases() {
    SurfacePaintHostMemoryScope scope(128ull<<20);
    // Equivalent physical triangles, including the 0.011 instance scale from
    // the cabbage-dog project. Apply scale before the early maximum cutoff.
    for (double scale : {0.011, 1., 10.}) {
        Input input; input.strip(1); input.roots={0u,4u};
        for (auto& vertex : input.mesh.its.vertices) vertex /= float(scale);
        page::GapOptions options; options.area_transform = Matrix3d::Identity()*scale;
        const auto analysis=page::analyze_gaps(input,input.mesh,[]{},options);
        require(analysis->components.size()==2u &&
            std::abs(analysis->components[0].area-.5f)<1e-5f,
            "Gap uses local area or clamps before applying instance scale");
        require(page::make_gap_region(*analysis,.49f,{},[]{})->cells.empty() &&
            page::make_gap_region(*analysis,.51f,{},[]{})->cells.size()==2u,
            "Equivalent physical geometry has different Gap membership");
    }
    Matrix3d scale=Vec3d(2.,3.,4.).asDiagonal();
    const Matrix3d rotation=Eigen::AngleAxisd(.7,Vec3d(1.,2.,3.).normalized()).toRotationMatrix();
    const Matrix3d mirror=Vec3d(-1.,1.,1.).asDiagonal();
    for (int axis=0;axis<3;++axis) {
        Input input;input.strip(1);input.roots={0u,4u};
        for(auto& vertex:input.mesh.its.vertices) {
            const Vec3f xy=vertex;vertex.setZero();
            vertex[(axis+1)%3]=xy.x();vertex[(axis+2)%3]=xy.y();
        }
        const double expected=axis==0?6.:axis==1?4.:3.;
        page::GapOptions options;options.area_transform=rotation*mirror*scale*.5;
        const auto analysis=page::analyze_gaps(input,input.mesh,[]{},options);
        require(analysis->components.size()==2u &&
            std::abs(analysis->components[0].area-expected*.25)<1e-6,
            "Gap nonuniform area depends incorrectly on orientation/handedness");
        // Rotated volume under a nonuniformly scaled instance: compare with
        // independently baked geometry instead of a determinant-based oracle.
        options.area_transform=scale*rotation*.25;
        Input baked; baked.strip(1);baked.roots=input.roots;
        for(size_t i=0;i<input.mesh.its.vertices.size();++i)
            baked.mesh.its.vertices[i]=(options.area_transform*input.mesh.its.vertices[i].cast<double>()).cast<float>();
        const auto transformed=page::analyze_gaps(input,input.mesh,[]{},options);
        const auto oracle=page::analyze_gaps(baked,baked.mesh,[]{});
        require(transformed->components.size()==oracle->components.size() &&
            std::abs(transformed->components[0].area-oracle->components[0].area)<1e-6,
            "Instance/volume composition differs from physically transformed geometry");
    }
}
void bounded_cases() {
    Input input; input.strip(2000); input.roots.back() = 2u;
    SurfacePaintHostMemoryScope scope(128ull<<20);
    auto result = page::analyze_gaps(input, input.mesh, []{});
    require(result->stats.scanned_roots == 4000u && result->stats.excluded_prefixes > 0u &&
        result->components.size() == 1u && result->members.size() == 1u &&
        result->components.front().target == 4u, "Gap large-prefix exclusion hid an unclassified tail");
    require(result->stats.mixed_peak_bytes < (1ull<<20), "Uniform large component retained mixed-leaf proofs");
    Input zero; zero.strip(2000);
    for (auto& vertex : zero.mesh.its.vertices) vertex.setZero();
    {
        SurfacePaintHostMemoryScope limited(32u<<10);
        rejects([&] { page::analyze_gaps(zero, zero.mesh, []{}); },
            "Gap published an incomplete huge zero-area component under insufficient memory");
        require(limited.valid && limited.used_bytes == 0u, "Rejected Gap left private allocations behind");
    }
    Input alternating; alternating.strip(32);
    for (size_t i=0;i<alternating.roots.size();++i) alternating.roots[i]=uint32_t(i%2u);
    page::GapOptions options; options.cache_limit_bytes = 1024u;
    rejects([&] { page::analyze_gaps(alternating, alternating.mesh, []{}, options); },
        "Gap published a partial small-component cache");
}
void guard_and_ownership_cases() {
    Input input; input.strip(4); input.roots.back()=2u;
    {
        SurfacePaintHostMemoryScope scope(128ull<<20);
        size_t checks=0;
        rejects([&] { page::analyze_gaps(input,input.mesh,[&]{ if(++checks==12u) throw std::runtime_error("cancelled"); }); },
            "Gap ignored cancellation");
        require(scope.valid && scope.used_bytes == 0u, "Cancelled Gap leaked working storage");
        checks=0;
        rejects([&] { page::analyze_gaps(input,input.mesh,[&]{ if(++checks==12u) input.stale=true; }); },
            "Gap published after a version change"); input.stale=false;
        input.pressure=true;
        rejects([&] { page::analyze_gaps(input,input.mesh,[]{}); }, "Gap bypassed source pressure guard"); input.pressure=false;
    }
    std::shared_ptr<page::GapAnalysis> retained;
    std::exception_ptr worker_error;
    std::thread worker([&]{try {SurfacePaintHostMemoryScope scope(128ull<<20);
        retained=page::analyze_gaps(input,input.mesh,[]{});
        require(scope.valid && scope.used_bytes==0u,"Published Gap cache remained in the producer TLS quota");
        }catch(...){worker_error=std::current_exception();}}); worker.join();
    if(worker_error)std::rethrow_exception(worker_error);
    {
        const auto retained_bytes=retained->accounted_bytes();
        SurfacePaintHostMemoryScope limited(128u);
        rejects([&]{page::make_gap_region(*retained,5.f,{},[]{});},"Gap output bypassed the private memory cap");
        require(limited.valid && limited.used_bytes==0u && retained->accounted_bytes()==retained_bytes,
            "Failed Gap filtering damaged the retained analysis or its charge");
    }
    {
        SurfacePaintHostMemoryScope unrelated(128ull<<20);
        SurfacePaintRevision revision;
        auto region=page::make_gap_region(*retained,5.f,revision,[]{});
        require(unrelated.valid && unrelated.used_bytes==0u,"Published Gap region remained in producer TLS quota");
        retained.reset(); region.reset();
        require(unrelated.valid && unrelated.used_bytes==0u,"Foreign Gap release corrupted a new TLS quota");
    }
    rejects([&]{page::analyze_gaps(input,input.mesh,[]{});},"Gap accepted a missing private Host quota");
    {
        SurfacePaintHostMemoryScope scope(128ull<<20);
        Input malformed;malformed.strip(1u);malformed.roots[0]=0x80000000u;
        malformed.groups={{0x80000000u,0x80000000u,0x80000000u,0x80000000u}};
        rejects([&]{page::analyze_gaps(malformed,malformed.mesh,[]{});},"Gap accepted cyclic/unbounded physical depth");
        require(scope.valid && scope.used_bytes==0u,"Malformed Gap source leaked private allocations");
        const auto old_limit=surface_paint_host_memory().stats().limit_bytes;
        const auto occupied=surface_paint_host_memory().stats().used_bytes;
        surface_paint_host_memory().set_limit(occupied);
        bool failed=false;
        try{page::analyze_gaps(input,input.mesh,[]{});}catch(const std::bad_alloc&){failed=true;}
        surface_paint_host_memory().set_limit(old_limit);
        require(failed && scope.valid && scope.used_bytes==0u,"Gap bypassed the global Host cap or leaked its rejection");
    }
}
// An ephemeral-token Source models the Page handle table's reset contract.
// Stable keys remain valid; any token borrowed before reset is rejected.
struct Rekeyed final : page::Source {
    Input& input;std::vector<uint32_t> groups;uint32_t base=0u;uint64_t resets=0u;
    explicit Rekeyed(Input& input):input(input){}
    uint32_t facets()const override{return input.facets();}
    uint32_t group_count()const override{return base+uint32_t(groups.size());}
    uint32_t convert(uint32_t token) {
        if(token<=64u)return token;
        const uint32_t index=uint32_t(groups.size());groups.push_back(token&0x7fffffffu);
        return 0x80000000u|(base+index);
    }
    uint32_t root_token(uint32_t root)override{return convert(input.root_token(root));}
    std::array<uint32_t,4> children(uint32_t group)override{
        require(group>=base && group-base<groups.size(),"Gap reused a borrowed token after reset");
        auto values=input.children(groups[group-base]);for(auto& value:values)value=convert(value);return values;
    }
    page::Link neighbor(uint32_t root,uint32_t edge)override{return input.neighbor(root,edge);}
    void check()override{input.check();}
    void reset_tokens()override{base+=uint32_t(groups.size())+1u;groups.clear();++resets;}
};
struct OracleLeaf {page::Key key;uint32_t material;std::array<Vec3f,3> vertices;};
std::vector<OracleLeaf> oracle_leaves(const Input& input) {
    std::vector<OracleLeaf> result;
    const auto append=[&](auto&& self,uint32_t root,uint32_t token,uint64_t path,uint32_t depth,
        const std::array<Vec3f,3>& vertices)->void {
        if(token<=64u){result.push_back({{root,uint32_t(path),uint32_t(path>>32u),depth},token,vertices});return;}
        const Vec3f ab=.5f*(vertices[0]+vertices[1]),bc=.5f*(vertices[1]+vertices[2]),ca=.5f*(vertices[2]+vertices[0]);
        const std::array<std::array<Vec3f,3>,4> children{{{vertices[0],ab,ca},{ab,vertices[1],bc},
            {bc,vertices[2],ca},{ab,bc,ca}}};
        for(uint32_t child=0;child<4u;++child)
            self(self,root,input.groups.at(token&0x7fffffffu)[child],path|(uint64_t(child)<<(2u*depth)),depth+1u,children[child]);
    };
    for(uint32_t root=0u;root<input.facets();++root) {
        const auto& f=input.mesh.its.indices[root];
        append(append,root,input.roots[root],0u,0u,
            {input.mesh.its.vertices[f[0]],input.mesh.its.vertices[f[1]],input.mesh.its.vertices[f[2]]});
    }
    return result;
}
bool shared_edge(const OracleLeaf& left,const OracleLeaf& right) {
    const auto cross=[](const Vec3f& a,const Vec3f& b,const Vec3f& c) {
        return (b.x()-a.x())*(c.y()-a.y())-(b.y()-a.y())*(c.x()-a.x());};
    for(size_t a=0;a<3u;++a)for(size_t b=0;b<3u;++b) {
        const auto& p=left.vertices[a];const auto& q=left.vertices[(a+1u)%3u];
        const auto& r=right.vertices[b];const auto& s=right.vertices[(b+1u)%3u];
        if(cross(p,q,r)!=0.f || cross(p,q,s)!=0.f)continue;
        if(cross(p,q,left.vertices[(a+2u)%3u])*cross(p,q,right.vertices[(b+2u)%3u])>=0.f)continue;
        const int axis=p.x()==q.x()?1:0;
        if(std::max(std::min(p[axis],q[axis]),std::min(r[axis],s[axis]))<
           std::min(std::max(p[axis],q[axis]),std::max(r[axis],s[axis])))return true;
    }
    return false;
}
std::map<page::Key,uint32_t> oracle_region(const std::vector<OracleLeaf>& leaves,float threshold) {
    std::vector<std::vector<size_t>> neighbors(leaves.size());
    for(size_t a=0;a<leaves.size();++a)for(size_t b=a+1u;b<leaves.size();++b)
        if(shared_edge(leaves[a],leaves[b])){neighbors[a].push_back(b);neighbors[b].push_back(a);}
    std::vector<bool> seen(leaves.size());std::map<page::Key,uint32_t> result;
    for(size_t first=0;first<leaves.size();++first)if(!seen[first]) {
        std::vector<size_t> component{first};seen[first]=true;double area=0.;uint32_t target=UINT32_MAX;
        for(size_t position=0;position<component.size();++position) {
            const auto index=component[position];const auto& leaf=leaves[index];
            area+=std::abs((leaf.vertices[0]-leaf.vertices[1]).cross(leaf.vertices[0]-leaf.vertices[2]).norm())/2.;
            for(const auto adjacent:neighbors[index]) {
                if(leaves[adjacent].material!=leaf.material)target=std::min(target,leaves[adjacent].material);
                else if(!seen[adjacent]){seen[adjacent]=true;component.push_back(adjacent);}
            }
        }
        if(float(area)<threshold && target!=UINT32_MAX)for(const auto index:component)result.emplace(leaves[index].key,target);
    }
    return result;
}
void physical_oracle_cases() {
    uint32_t random=0x6a90b31u;
    const auto next=[&]{random=1664525u*random+1013904223u;return random;};
    for(uint32_t scenario=0u;scenario<24u;++scenario) {
        Input input;input.strip(2u);
        const auto tree=[&](auto&& self,uint32_t depth)->uint32_t{
            if(depth==3u || (next()%4u)==0u)return next()%4u;
            const uint32_t group=uint32_t(input.groups.size());input.groups.push_back({});
            std::array<uint32_t,4> values{};for(auto& value:values)value=self(self,depth+1u);
            input.groups[group]=values;return 0x80000000u|group;
        };
        for(auto& root:input.roots)root=tree(tree,0u);
        if(scenario%3u==0u)for(auto& point:input.mesh.its.vertices)point.y()*=8.f;
        const auto leaves=oracle_leaves(input);Rekeyed source(input);
        SurfacePaintHostMemoryScope scope(128ull<<20);
        auto analysis=page::analyze_gaps(source,input.mesh,[]{});
        require(analysis->stats.leaves==leaves.size() && source.resets>0u,"Gap omitted physical leaves or token resets");
        for(float threshold:{0.f,.125f,.5f,1.f,5.f}) {
            auto region=page::make_gap_region(*analysis,threshold,{},[]{});
            std::map<page::Key,uint32_t> actual;
            for(const auto& cell:region->cells)actual.emplace(page::Key{cell.key.facet_id,uint32_t(cell.key.child_path),
                uint32_t(cell.key.child_path>>32u),cell.key.level},cell.target);
            require(actual==oracle_region(leaves,threshold),"Gap differs from independent geometric all-leaf components");
        }
    }
    // Every first-root leaf is too large by itself. Its mixed proofs are
    // discarded at root completion; tiny same-color cells on the next root
    // must still inherit that exclusion through their actual shared edge.
    Input large;large.strip(1u);large.mesh.its.vertices[0].y()=-48.f;
    large.roots={0x80000000u,0x80000001u};large.groups={{4u,4u,4u,4u},{4u,4u,4u,4u}};
    SurfacePaintHostMemoryScope scope(128ull<<20);Rekeyed source(large);
    auto analysis=page::analyze_gaps(source,large.mesh,[]{});
    require(analysis->components.empty() && analysis->stats.scanned_roots==2u && analysis->stats.leaves==8u,
        "Gap forgot a completed mixed root's exclusion proof");
}
void legacy_topology_cases() {
    Input input;input.strip(1u);
    std::vector<Vec3i32> neighbors{{-1,1,-1},{-1,-1,0}};
    const auto forward=page::gap_legacy_neighbor(input.mesh,neighbors,0u,1u);
    const auto backward=page::gap_legacy_neighbor(input.mesh,neighbors,1u,2u);
    require(forward.root==1u && forward.edge==2u && forward.flip &&
        backward.root==0u && backward.edge==1u && backward.flip,
        "Gap changed the immutable opposite-edge pairing");
    const auto border=page::gap_legacy_neighbor(input.mesh,neighbors,0u,0u);
    require(border.root==UINT32_MAX && border.edge==255u && !border.flip,"Gap linked an open source edge");

    // Same winding is not a legal old-selector neighbor. Preserve the actual
    // open pair, and reject an inconsistent caller table rather than welding it.
    std::swap(input.mesh.its.indices[1][0],input.mesh.its.indices[1][2]);
    neighbors[0][1]=neighbors[1][2]=-1;
    require(page::gap_legacy_neighbor(input.mesh,neighbors,0u,1u).root==UINT32_MAX,
        "Gap connected same-winding faces rejected by legacy topology");
    neighbors[0][1]=1;neighbors[1][2]=0;
    rejects([&]{page::gap_legacy_neighbor(input.mesh,neighbors,0u,1u);},
        "Gap silently accepted a same-winding neighbor table");
    std::swap(input.mesh.its.indices[1][0],input.mesh.its.indices[1][2]);
    neighbors[1][2]=-1;
    rejects([&]{page::gap_legacy_neighbor(input.mesh,neighbors,0u,1u);},
        "Gap accepted a nonreciprocal immutable neighbor");

    // Three faces share this geometric edge. The existing owner paired face
    // zero with face two, and left face one open. Never choose a new partner.
    input.mesh.its.vertices.emplace_back(1.f,1.f,1.f);
    input.mesh.its.indices.emplace_back(2,4,1);input.roots={4u,2u,0u};
    neighbors={{-1,2,-1},{-1,-1,-1},{-1,-1,0}};
    const auto paired=page::gap_legacy_neighbor(input.mesh,neighbors,0u,1u);
    require(paired.root==2u && paired.edge==2u && paired.flip &&
        page::gap_legacy_neighbor(input.mesh,neighbors,2u,2u).root==0u &&
        page::gap_legacy_neighbor(input.mesh,neighbors,1u,2u).root==UINT32_MAX,
        "Gap replaced the legacy non-manifold edge pairing");
    struct LegacySource final : page::Source {
        Input& input;const std::vector<Vec3i32>& neighbors;
        LegacySource(Input& input,const std::vector<Vec3i32>& neighbors):input(input),neighbors(neighbors){}
        uint32_t facets()const override{return input.facets();}
        uint32_t group_count()const override{return input.group_count();}
        uint32_t root_token(uint32_t root)override{return input.root_token(root);}
        std::array<uint32_t,4> children(uint32_t group)override{return input.children(group);}
        page::Link neighbor(uint32_t root,uint32_t edge)override{return page::gap_legacy_neighbor(input.mesh,neighbors,root,edge);}
        void check()override{input.check();}
    } source(input,neighbors);
    SurfacePaintHostMemoryScope scope(128ull<<20);
    auto analysis=page::analyze_gaps(source,input.mesh,[]{});
    auto region=page::make_gap_region(*analysis,5.f,{},[]{});
    require(region->cells.size()==2u && region->cells[0].key.facet_id==0u && region->cells[0].target==0u &&
        region->cells[1].key.facet_id==2u && region->cells[1].target==4u,
        "Gap analysis propagated across the unpaired non-manifold face");
    neighbors[2][2]=-1;
    rejects([&]{page::analyze_gaps(source,input.mesh,[]{});},"Gap analysis accepted a nonreciprocal legacy pairing");
}
void interrupted_progress_case() {
    Input input;input.strip(2000u);
    SurfacePaintHostMemoryScope scope(128ull<<20);
    page::GapStats progress;page::GapOptions options;options.progress=&progress;
    bool interrupted=false;
    try {page::analyze_gaps(input,input.mesh,[&]{if(input.operations>5000u)throw std::runtime_error("diagnostic interruption");},options);}
    catch(const std::exception&){interrupted=true;}
    require(interrupted && progress.scanned_roots>0u && progress.scanned_roots<input.facets() &&
        progress.leaves>0u && progress.work_peak_bytes>0u,
        "Gap lost completed-root/leaf/memory progress when analysis was interrupted");
    require(scope.valid && scope.used_bytes==0u,"Interrupted diagnostic retained unpublished Gap storage");
}
void excluded_contact_case() {
    Input input;
    input.mesh.its.vertices={{0.f,0.f,0.f},{1.f,0.f,0.f},{0.f,20.f,0.f},{1.f,-1.f,0.f}};
    input.mesh.its.indices={{0,1,2},{1,0,3}};
    input.roots={4u,4u};input.links.resize(2u);input.pair(0u,0u,1u,0u);
    struct Probe final : page::Source {
        Input& input;uint64_t later_edges=0,steps=0;bool forbid_later=false;
        explicit Probe(Input& input):input(input){}
        uint32_t facets()const override{return input.facets();}
        uint32_t group_count()const override{return input.group_count();}
        uint32_t root_token(uint32_t root)override{return input.root_token(root);}
        std::array<uint32_t,4> children(uint32_t group)override{return input.children(group);}
        page::Link neighbor(uint32_t root,uint32_t edge)override{
            if(root==1u && edge>0u){++later_edges;require(!forbid_later,"late edge validation");}
            return input.neighbor(root,edge);
        }
        void check()override{input.check();}
        void step()override{++steps;check();}
    } source(input);
    SurfacePaintHostMemoryScope scope(128ull<<20);
    auto result=page::analyze_gaps(source,input.mesh,[]{});
    require(result->components.empty() && result->stats.scanned_roots==2u,"Gap lost full-domain exclusion");
    require(source.later_edges==0u,"Gap traversed later edges after a complete non-candidate contact proof");
    {
        SurfacePaintHostVector<page::detail::PhysicalContact> contacts;page::detail::PhysicalTraversalStats stats;
        source.steps=0;uint64_t checkpoints=0;
        page::detail::physical_contacts(source,{1u,0u,0u,0u},contacts,[&]{++checkpoints;source.step();},
            [](const auto&){return true;},stats,32768u);
        require(stats.contact_frames==1u && source.steps==checkpoints+3u,
            "Gap physical frame still validates the same checkpoint twice");
    }
    input.roots[0]=2u;source.forbid_later=true;
    rejects([&]{page::analyze_gaps(source,input.mesh,[]{});},
        "Gap skipped later topology validation for an unproven small component");
    source.forbid_later=false;input.roots[0]=0x80000000u;input.groups={{4u,0x80000001u,4u,4u}};
    {
        SurfacePaintHostVector<page::detail::PhysicalContact> contacts;page::detail::PhysicalTraversalStats stats;
        bool visited=false;
        rejects([&]{page::detail::physical_contacts(source,{1u,0u,0u,0u},contacts,[&]{source.step();},
            [&](const auto&){visited=true;return false;},stats,32768u);},"Gap skipped a malformed remainder of the current shared edge");
        require(!visited,"Gap let a visitor reject before complete current-edge qualification");
    }
}
// A lazy Page-like Source: immutable input groups are borrowed, while handle
// registration and child memo allocations use the real paint Host allocator.
// This measures CPU traversal/memo costs, not GPU readback or Page encoding.
struct MemoSource final : page::Source {
    struct Entry {uint32_t original;std::array<uint32_t,4> children{};bool ready=false;};
    Input& input;
    SurfacePaintHostVector<Entry> handles;
    std::unordered_map<uint32_t,uint32_t,std::hash<uint32_t>,std::equal_to<uint32_t>,
        page::detail::Allocator<std::pair<const uint32_t,uint32_t>>> indices;
    uint64_t reads=0,hits=0,resets=0,peak=0,steps=0,root_reads=0;
    explicit MemoSource(Input& input):input(input){}
    uint32_t facets()const override{return input.facets();}
    uint32_t group_count()const override{return uint32_t(handles.size());}
    uint32_t convert(uint32_t token) {
        if(token<=64u)return token;
        const uint32_t original=token&0x7fffffffu;
        const auto found=indices.find(original);
        if(found!=indices.end())return 0x80000000u|found->second;
        const uint32_t index=uint32_t(handles.size());handles.push_back({original});indices.emplace(original,index);
        peak=std::max(peak,uint64_t(handles.size()));return 0x80000000u|index;
    }
    uint32_t root_token(uint32_t root)override{++root_reads;return convert(input.root_token(root));}
    std::array<uint32_t,4> children(uint32_t group)override{
        check();require(group<handles.size(),"Gap memo source used a stale handle");
        if(handles[group].ready){++hits;return handles[group].children;}
        ++reads;auto result=input.children(handles[group].original);
        for(auto& child:result)child=convert(child);
        handles[group].children=result;handles[group].ready=true;return result;
    }
    page::Link neighbor(uint32_t root,uint32_t edge)override{return input.neighbor(root,edge);}
    void check()override{input.check();}
    void step()override{++steps;check();}
    void reset_tokens()override{check();indices.clear();handles.clear();++resets;}
};
void subdivided_strip(Input& input,uint32_t squares,uint32_t depth) {
    input.strip(squares);
    const auto tree=[&](auto&& self,uint32_t remaining,bool marked)->uint32_t {
        if(remaining==0u)return marked?2u:4u;
        const uint32_t group=uint32_t(input.groups.size());input.groups.push_back({});
        std::array<uint32_t,4> values{};
        for(uint32_t child=0;child<4u;++child)values[child]=self(self,remaining-1u,marked && child==0u);
        input.groups[group]=values;return 0x80000000u|group;
    };
    for(auto& root:input.roots)root=tree(tree,depth,true);
}
struct CacheRun {
    std::shared_ptr<page::GapAnalysis> analysis;
    page::GapStats progress;
    uint64_t reads=0,hits=0,resets=0,peak=0,host_peak=0,steps=0,root_reads=0;
    double milliseconds=0.;
};
CacheRun cache_run(Input& input,uint32_t watermark) {
    using Clock=std::chrono::steady_clock;
    CacheRun result;SurfacePaintHostMemoryScope scope(128ull<<20);
    const auto started=Clock::now();uint64_t steps=0;
    {
        MemoSource source(input);page::GapOptions options;
        if(watermark)options.token_reset_groups=watermark;
        options.progress=&result.progress;
        result.analysis=page::analyze_gaps(source,input.mesh,[&]{
            if((++steps&1023u)==0u)require(Clock::now()-started<std::chrono::seconds(30),"Gap synthetic 30 second deadline");
        },options);
        result.milliseconds=std::chrono::duration<double,std::milli>(Clock::now()-started).count();
        result.reads=source.reads;result.hits=source.hits;result.resets=source.resets;result.peak=source.peak;
        result.host_peak=scope.peak_bytes;result.steps=source.steps;result.root_reads=source.root_reads;
    }
    require(scope.valid && scope.used_bytes==0u,"Gap memo benchmark retained private Source memory");
    return result;
}
void same_analysis(const page::GapAnalysis& expected,const page::GapAnalysis& actual) {
    require(expected.members==actual.members && expected.components.size()==actual.components.size(),
        "Token window changed complete Gap component membership");
    for(size_t i=0;i<expected.components.size();++i) {
        const auto& a=expected.components[i];const auto& b=actual.components[i];
        require(a.first==b.first && a.count==b.count && a.target==b.target && a.area==b.area,
            "Token window changed Gap target/area or frozen component grouping");
    }
}
void token_window_cases() {
    Input input;subdivided_strip(input,32u,3u);
    const auto eager=cache_run(input,1u),bounded=cache_run(input,64u),memoized=cache_run(input,32768u);
    same_analysis(*eager.analysis,*bounded.analysis);same_analysis(*eager.analysis,*memoized.analysis);
    require(memoized.reads<eager.reads && memoized.hits>0u && memoized.resets<eager.resets,
        "Gap safe token window did not reuse physical child pages");
    const auto production_default=cache_run(input,0u);
    same_analysis(*memoized.analysis,*production_default.analysis);
    require(production_default.reads==memoized.reads && production_default.resets==memoized.resets,
        "Gap production default still rereads child payloads at eager reset boundaries");
    require(bounded.resets>1u && bounded.peak<=64u+256u && bounded.host_peak<=(128ull<<20),
        "Gap token window did not reset at complete local traversal boundaries");
    require(memoized.progress.token_resets==memoized.resets && memoized.progress.token_groups_peak==memoized.peak &&
        memoized.progress.contact_frames>0u && memoized.progress.component_leaves>0u &&
        memoized.progress.enumerated_nodes>memoized.progress.leaves,
        "Gap progress lost physical work or lazy token accounting");
    SurfacePaintHostMemoryScope scope(128ull<<20);page::GapOptions options;options.token_reset_groups=131073u;
    rejects([&]{page::analyze_gaps(input,input.mesh,[] {},options);},"Gap increased the supported token window limit");
}
void prefix_work_cases() {
    Input input;input.strip(256u);
    const auto run=cache_run(input,0u);
    const auto& p=run.progress;
    require(p.scanned_roots==input.facets() && p.leaves==input.facets() &&
        p.skipped_uniform_roots>0u && p.enumerated_nodes+p.skipped_uniform_roots==input.facets(),
        "Gap skipped a root without preserving complete classification counts");
    require(run.root_reads==p.enumerated_nodes+p.contact_queries,
        "Gap reread a proven uniform root outside necessary physical contacts");
    require(p.contact_stops>0u && run.analysis->members.empty(),
        "Gap non-candidate proof was not reused or produced a partial selected component");
}

using ContactRecord=std::tuple<page::Key,uint32_t,int64_t,int64_t>;
std::vector<ContactRecord> contact_records(page::Source& source,const page::Key& key,bool reference,
    page::detail::PhysicalTraversalStats& stats) {
    SurfacePaintHostVector<page::detail::PhysicalContact> contacts;std::vector<ContactRecord> result;
    const auto check=[&]{source.step();};
    const auto visit=[&](const auto& contact){result.emplace_back(contact.key,contact.state,contact.lo,contact.hi);return true;};
    if(reference) {
        SurfacePaintHostVector<page::detail::Contact> reference_contacts;
        page::detail::reference::physical_contacts(source,key,reference_contacts,check,visit,stats,64u);
    }
    else page::detail::physical_contacts(source,key,contacts,check,visit,stats,64u);
    std::sort(result.begin(),result.end());return result;
}

void compare_all_contacts(Input& input) {
    SurfacePaintHostMemoryScope scope(128ull<<20);
    page::detail::PhysicalTraversalStats before,after;Rekeyed old_source(input),new_source(input);
    for(const auto& leaf:oracle_leaves(input))
        require(contact_records(old_source,leaf.key,true,before)==contact_records(new_source,leaf.key,false,after),
            "Gap neighbor seek changed a coarse/fine, orientation or depth-31 contact record");
}
void contact_edge_grid_cases() {
    using Edge=std::array<page::detail::Point,2>;
    for(uint32_t depth=0u;depth<=6u;++depth) {
        Input input;subdivided_strip(input,1u,depth);
        input.roots.resize(1u);input.mesh.its.indices.resize(1u);input.links.assign(1u,{});
        std::map<Edge,std::vector<std::pair<page::Key,uint32_t>>> edges;
        const auto leaves=oracle_leaves(input);
        for(const auto& leaf:leaves) {
            const auto triangle=page::detail::triangle(leaf.key);
            for(uint32_t e=0;e<3u;++e) {
                Edge edge{triangle[e],triangle[(e+1u)%3u]};std::sort(edge.begin(),edge.end());
                edges[edge].push_back({leaf.key,leaf.material});
            }
        }
        SurfacePaintHostMemoryScope scope(128ull<<20);Rekeyed source(input);
        page::detail::PhysicalTraversalStats stats;
        for(const auto& leaf:leaves) {
            std::vector<ContactRecord> expected;const auto triangle=page::detail::triangle(leaf.key);
            for(uint32_t e=0;e<3u;++e) {
                Edge edge{triangle[e],triangle[(e+1u)%3u]};std::sort(edge.begin(),edge.end());
                const uint32_t axis=edge[0][0]==edge[1][0]?1u:0u;
                for(const auto& owner:edges.at(edge))if(owner.first!=leaf.key)
                    expected.emplace_back(owner.first,owner.second,std::min(edge[0][axis],edge[1][axis]),
                        std::max(edge[0][axis],edge[1][axis]));
            }
            std::sort(expected.begin(),expected.end());
            require(contact_records(source,leaf.key,false,stats)==expected,
                "Gap integer neighbor seek differs from independent full-grid shared-edge adjacency");
        }
    }
}
void contact_orientation_depth_cases() {
    for(uint32_t a=0;a<3u;++a)for(uint32_t b=0;b<3u;++b)for(bool flip:{false,true}) {
        Input input;subdivided_strip(input,1u,3u);input.links.assign(2u,{});input.pair(0u,a,1u,b,flip);
        compare_all_contacts(input);
        input.roots[0]=4u;compare_all_contacts(input); // Coarse leaf against a complete subdivided edge.
    }
    for(uint32_t pattern=0u;pattern<5u;++pattern) {
        Input input;input.strip(1u);
        const auto chain=[&](auto&& self,uint32_t depth,uint32_t limit)->uint32_t {
            if(depth==limit)return 2u;
            const auto group=uint32_t(input.groups.size());input.groups.push_back({4u,0u,1u,3u});
            const uint32_t child=pattern<4u?pattern:depth%4u;
            input.groups[group][child]=self(self,depth+1u,limit);return 0x80000000u|group;
        };
        input.roots[0]=chain(chain,0u,31u);input.roots[1]=chain(chain,0u,30u);
        for(uint32_t a=0;a<3u;++a)for(uint32_t b=0;b<3u;++b)for(bool flip:{false,true}) {
            input.links.assign(2u,{});input.pair(0u,a,1u,b,flip);compare_all_contacts(input);
        }
    }
}

void centroid_formula_cases() {
    const auto reference_inside=[](const page::detail::Triangle& t,page::detail::Point q) {
        for(uint32_t edge=0u;edge<3u;++edge) {
            const auto l=page::detail::line(t[edge],t[(edge+1u)%3u]);
            const auto side=l.at(t[(edge+2u)%3u]);
            const int64_t value=l.dx*q[1]-l.dy*q[0]-3*l.constant;
            if((side>0 && value<=0) || (side<0 && value>=0))return false;
        }
        return true;
    };
    const auto verify=[&](uint64_t path,uint32_t depth) {
        const auto leaf=page::detail::triangle({0u,uint32_t(path),uint32_t(path>>32u),depth});
        const page::detail::Point probe{leaf[0][0]+leaf[1][0]+leaf[2][0],leaf[0][1]+leaf[1][1]+leaf[2][1]};
        const int64_t n=3*page::detail::D;std::array<int64_t,3> q{n-probe[0]-probe[1],probe[0],probe[1]};
        auto triangle=page::detail::Root;
        for(uint32_t level=0;level<depth;++level) {
            uint32_t expected=UINT32_MAX;
            for(uint32_t child=0;child<4u;++child)if(reference_inside(page::detail::child_triangle(triangle,child),probe)) {
                require(expected==UINT32_MAX,"independent centroid oracle found two children");expected=child;
            }
            require(q[0]!=n/2 && q[1]!=n/2 && q[2]!=n/2,"dyadic centroid lies on a midpoint tie");
            const uint32_t child=page::detail::physical_neighbor_child(q);
            require(child==expected && child==((path>>(2u*level))&3u) && q[0]>0 && q[1]>0 && q[2]>0 &&
                q[0]+q[1]+q[2]==n,"integer centroid transition changed child order, range or barycentric sum");
            triangle=page::detail::child_triangle(triangle,child);
        }
    };
    for(uint32_t depth=0;depth<=6u;++depth)for(uint64_t path=0;path<(uint64_t(1)<<(2u*depth));++path)verify(path,depth);
    uint64_t random=0x93175bd604a2cc19ull;
    for(uint32_t i=0;i<256u;++i){random=random*6364136223846793005ull+1u;verify(random&((uint64_t(1)<<62u)-1u),31u);}
}

void contact_seek_guard_cases() {
    Input input;subdivided_strip(input,1u,4u);
    SurfacePaintHostMemoryScope scope(128ull<<20);page::detail::PhysicalTraversalStats stats;
    const auto check=[&]{input.step();};
    rejects([&]{page::detail::physical_contact_start(input,0u,4u,{0,page::detail::D},check,stats);},
        "Gap accepted a centroid on the outer boundary");
    rejects([&]{page::detail::physical_contact_start(input,0u,4u,{page::detail::D,page::detail::D/2},check,stats);},
        "Gap assigned a child-boundary point using an epsilon/tie rule");
    rejects([&]{page::detail::physical_contact_start(input,0u,32u,{page::detail::D,page::detail::D},check,stats);},
        "Gap accepted a path beyond the integer depth bound");
    for(uint32_t vertex=0u;vertex<3u;++vertex) {
        std::array<int64_t,3> q{3*page::detail::D/4,3*page::detail::D/4,3*page::detail::D/4};
        q[vertex]=3*page::detail::D/2;
        rejects([&]{page::detail::physical_neighbor_child(q);},"Gap accepted a midpoint barycentric tie");
    }
    uint32_t calls=0u;SurfacePaintHostVector<page::detail::PhysicalContact> contacts;bool visited=false;
    rejects([&]{page::detail::physical_contacts(input,{0u,0u,0u,4u},contacts,
        [&]{if(++calls==3u)throw std::runtime_error("cancelled during seek");input.step();},
        [&](const auto&){visited=true;return true;},stats,64u);},"Gap ignored cancellation during direct seek");
    require(!visited,"Gap published an edge before cancelled seek and coverage completed");
    {
        SurfacePaintHostMemoryScope denied(0u);
        rejects([&]{page::detail::physical_contacts(input,{0u,0u,0u,4u},contacts,check,
            [](const auto&){return true;},stats,64u);},"Gap seek bypassed the contact-buffer memory cap");
        require(denied.valid && denied.used_bytes==0u,"Gap failed seek retained private contact allocations");
    }
}

void contact_seek_cases() {
    Input input;subdivided_strip(input,1u,4u);
    SurfacePaintHostMemoryScope scope(128ull<<20);
    page::detail::PhysicalTraversalStats before,after;Rekeyed old_source(input),new_source(input);
    for(const auto& leaf:oracle_leaves(input))
        require(contact_records(old_source,leaf.key,true,before)==contact_records(new_source,leaf.key,false,after),
            "Gap direct neighbor seek changed exact physical contacts");
    require(after.contact_frames*4u<before.contact_frames &&
        after.contact_frames+after.contact_seek_steps<before.contact_frames,
        "Gap contacts still begin a branching DFS at the root for every physical leaf edge");
}


void enumeration_batch_cases() {
    Input shallow;subdivided_strip(shallow,32u,3u);
    const auto counted=cache_run(shallow,64u);
    require(counted.root_reads>=counted.progress.contact_queries &&
        counted.root_reads-counted.progress.contact_queries<counted.progress.enumerated_nodes/4u,
        "Gap enumeration still reloads every physical node path from the root");
    Input large;subdivided_strip(large,1u,7u); // 16384 leaves per root crosses several 4096-leaf batches.
    const auto expected=cache_run(large,64u);
    SurfacePaintHostMemoryScope scope(128ull<<20);Rekeyed source(large);page::GapOptions options;
    options.token_reset_groups=64u;
    auto actual=page::analyze_gaps(source,large.mesh,[] {},options);
    same_analysis(*expected.analysis,*actual);
    require(actual->stats.leaves==32768u && actual->stats.scanned_roots==2u && source.resets>1u &&
        actual->stats.enumeration_batches==8u && actual->stats.enumeration_reloads==6u && expected.peak<2048u,
        "Gap leaf batches lost classification, retained whole-root tokens or failed to reload pending mixed frames");
    for(uint32_t failure=0;failure<3u;++failure) {
        Input changing=large;SurfacePaintHostMemoryScope private_scope(128ull<<20);
        page::GapStats progress;page::GapOptions guarded;guarded.token_reset_groups=64u;guarded.progress=&progress;
        rejects([&]{page::analyze_gaps(changing,changing.mesh,[&]{
            if(changing.resets) {
                if(failure==0u)throw std::runtime_error("cancelled after prefetch");
                if(failure==1u)changing.stale=true;else changing.pressure=true;
            }
        },guarded);},"Gap published prefetched leaf states after cancellation, version change or low memory");
        require(progress.leaves==4096u && progress.enumeration_batches==1u && progress.scanned_roots==0u &&
            private_scope.valid && private_scope.used_bytes==0u,
            "Gap post-prefetch guard did not reject before publication or leaked private storage");
    }
}

void benchmark(uint32_t squares,uint32_t depth,uint32_t repetitions) {
    require(squares>0u && squares<=32768u && depth>0u && depth<=4u && repetitions>0u && repetitions<=5u,
        "Gap benchmark input range");
    Input input;subdivided_strip(input,squares,depth);
    std::vector<page::Key> expected_members;std::vector<page::GapComponent> expected_components;
    for(uint32_t repetition=0u;repetition<repetitions;++repetition) {
        // Alternate order across rounds to avoid always warming the last mode.
        const std::array<uint32_t,3> order=repetition%2u==0u?std::array<uint32_t,3>{1u,32768u,131072u}:
            std::array<uint32_t,3>{131072u,32768u,1u};
        for(uint32_t watermark:order) {
            auto run=cache_run(input,watermark);
            if(expected_members.empty()){expected_members=run.analysis->members;expected_components=run.analysis->components;}
            else {
                require(expected_members==run.analysis->members && expected_components.size()==run.analysis->components.size(),
                    "Gap benchmark membership differs between reset policies");
                for(size_t i=0;i<expected_components.size();++i) {
                    const auto& a=expected_components[i];const auto& b=run.analysis->components[i];
                    require(a.first==b.first && a.count==b.count && a.target==b.target && a.area==b.area,
                        "Gap benchmark area/neighbor differs between reset policies");
                }
            }
            const auto& p=run.progress;
            std::cout<<"{\"scenario\":\"synthetic_subdivided_strip\",\"repeat\":"<<repetition
                <<",\"token_reset_groups\":"<<watermark<<",\"roots\":"<<input.facets()
                <<",\"physical_groups\":"<<input.groups.size()<<",\"leaves\":"<<p.leaves
                <<",\"enumerated_nodes\":"<<p.enumerated_nodes<<",\"component_leaves\":"<<p.component_leaves
                <<",\"contacts\":"<<p.contacts<<",\"contact_frames\":"<<p.contact_frames
                <<",\"contact_seek_steps\":"<<p.contact_seek_steps
                <<",\"enumeration_batches\":"<<p.enumeration_batches<<",\"enumeration_reloads\":"<<p.enumeration_reloads
                <<",\"page_like_reads\":"<<run.reads<<",\"memo_hits\":"<<run.hits
                <<",\"token_resets\":"<<run.resets<<",\"token_groups_peak\":"<<run.peak
                <<",\"host_peak_bytes\":"<<run.host_peak<<",\"cache_bytes\":"<<run.analysis->accounted_bytes()
                <<",\"elapsed_ms\":"<<run.milliseconds<<",\"full_component_comparison\":true}\n"<<std::flush;
        }
    }
}
int main(int argc,char** argv) try {
    const auto baseline=surface_paint_host_memory().stats().used_bytes;
    if(argc>1 && std::string(argv[1])=="progress") {interrupted_progress_case();return 0;}
    if(argc>1 && std::string(argv[1])=="excluded") {excluded_contact_case();return 0;}
    if(argc>1 && std::string(argv[1])=="bench") {
        benchmark(argc>2?uint32_t(std::stoul(argv[2])):1024u,argc>3?uint32_t(std::stoul(argv[3])):3u,
            argc>4?uint32_t(std::stoul(argv[4])):3u);
        require(surface_paint_host_memory().stats().used_bytes==baseline,"Gap benchmark leaked global Host charges");return 0;
    }
    semantic_cases(); physical_area_cases(); bounded_cases(); guard_and_ownership_cases(); physical_oracle_cases(); legacy_topology_cases();
    interrupted_progress_case();
    excluded_contact_case();
    token_window_cases();
    prefix_work_cases();
    contact_seek_cases();
    contact_edge_grid_cases();
    contact_orientation_depth_cases();
    centroid_formula_cases();
    contact_seek_guard_cases();
    enumeration_batch_cases();
    require(surface_paint_host_memory().stats().used_bytes==baseline,"Gap native tests leaked global Host charges");
    std::cout << "Page Gap: all-state components, strict area, minimum neighbor, bounded prefixes and ownership passed\n";
    return 0;
} catch(const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
