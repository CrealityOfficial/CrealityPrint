#include "../hierarchy/CpuSparseCore.hpp"
#include <algorithm>
#include <iostream>
#include <set>
#include <vector>

namespace cpu = Slic3r::GUI::PageHoverTest::cpu_sparse;
static void require(bool value,const char* reason) { if(!value)throw std::runtime_error(reason); }
struct Source final:cpu::Source {
    std::vector<uint32_t> states{4,4,4};
    std::vector<std::array<cpu::Link,3>> links{3};
    std::vector<std::array<uint32_t,4>> pages;
    uint64_t checks=0,cancel_at=UINT64_MAX;
    uint32_t fail_group=UINT32_MAX;bool group_failed=false;
    uint32_t facets()const override{return uint32_t(states.size());}
    uint32_t group_count()const override{return uint32_t(pages.size());}
    uint32_t root_token(uint32_t root)override{return states.at(root);}
    std::array<uint32_t,4> children(uint32_t group)override {
        if(group==fail_group && !group_failed){group_failed=true;throw std::bad_alloc();}
        return pages.at(group);
    }
    cpu::Link neighbor(uint32_t root,uint32_t edge)override{return links.at(root).at(edge);}
    void check()override{if(++checks>=cancel_at)throw std::runtime_error("cancelled predicate query");}
    void join(uint32_t a,uint8_t ae,uint32_t b,uint8_t be) {
        links[a][ae]={b,be,true};links[b][be]={a,ae,true};
    }
    Source(){join(0,0,1,0);join(1,1,2,0);join(2,1,0,1);}
};
struct Filter final:cpu::Predicate {
    bool active=true;
    mutable size_t calls=0;
    bool filters_members()const override{return active;}
    uint32_t depth_limit=31u;
    uint32_t physical_limit=31u;
    uint32_t max_canonical_depth()const override{return depth_limit;}
    uint32_t max_physical_depth()const override{return physical_limit;}
    std::set<uint32_t> denied_roots;
    std::set<cpu::Key> denied_keys;
    std::set<std::pair<uint32_t,uint32_t>> blocked;
    bool admissible(const cpu::Key& key)const override {
        ++calls;return !denied_roots.count(key[0])&&!denied_keys.count(key);
    }
    bool cross(uint32_t from,uint32_t to)const override {
        ++calls;return !blocked.count(std::minmax(from,to));
    }
};
static std::set<cpu::Key> members(const cpu::Selection& value) {
    return {value.members.begin(),value.members.end()};
}
static std::set<cpu::Key> roots(std::initializer_list<uint32_t> input) {
    std::set<cpu::Key> result;for(auto root:input)result.insert({root,0,0,0});return result;
}
int main()try {
    Slic3r::SurfacePaintHostMemoryScope scope(128ull<<20);
    Source ring;Filter permissive;
    const auto old=cpu::select(ring,{0,0,0,0},4);
    cpu::QueryCosts candidate_costs;
    const auto accepted=cpu::select(ring,{0,0,0,0},4,&permissive,&candidate_costs);
    require(old.members==accepted.members&&old.boundaries==accepted.boundaries&&old.contours==accepted.contours,
        "permissive predicate changed old exact selection");

    require(candidate_costs.boundary_members==0u, "filtered selection repeated all-member neighbor search");

    Filter inactive;inactive.active=false;cpu::QueryCosts inactive_costs;
    const auto unfiltered=cpu::select(ring,{0,0,0,0},4,&inactive,&inactive_costs,nullptr,true);
    require(unfiltered.members==old.members&&unfiltered.contours==old.contours&&inactive.calls==0u&&inactive_costs.boundary_members==0u,
        "inactive predicates still ran a second boundary pass");

    Filter direct_block;direct_block.blocked.insert({0,2});
    const auto loop=cpu::select(ring,{0,0,0,0},4,&direct_block);
    require(members(loop)==roots({0,1,2})&&loop.boundaries.empty(),
        "angle-blocked edge became false contour despite alternate route");
    direct_block.blocked.insert({1,2});
    const auto separated=cpu::select(ring,{0,0,0,0},4,&direct_block);
    require(members(separated)==roots({0,1})&&separated.boundaries.size()==2,
        "same-color selected/unselected angle boundary missing");

    Filter clip;clip.denied_roots={0,2};
    const auto seed_exception=cpu::select(ring,{0,0,0,0},4,&clip);
    require(members(seed_exception)==roots({0,1})&&seed_exception.boundaries.size()==2,
        "clipped seed must enter legal neighbors and stay selected");
    const auto reversed=cpu::select(ring,{1,0,0,0},4,&clip);
    require(members(reversed)==roots({1})&&reversed.boundaries.size()==2,
        "ordinary expansion illegally entered clipped seed in reverse direction");

    Source mixed;mixed.states[2]=2;
    const auto colored=cpu::select(mixed,{0,0,0,0},4,&permissive);
    require(members(colored)==roots({0,1})&&colored.boundaries.size()==2,
        "angle predicate crossed a different paint state");

    Source fine;fine.states={0x80000000u,4};fine.links.assign(2,{});fine.join(0,0,1,0);
    fine.pages.push_back({4,4,2,4});Filter leaf_clip;leaf_clip.denied_keys.insert({0,0,0,1});
    const auto split=cpu::select(fine,{1,0,0,0},4,&leaf_clip);
    const std::set<cpu::Key> split_expected{{1,0,0,0},{0,1,0,1},{0,3,0,1}};
    require(members(split)==split_expected&&split.boundaries.size()==3,
        "coarse-fine contact lost coverage or clipped/material boundary");

    Source coarse;coarse.states={4,4};coarse.links.assign(2,{});coarse.join(0,0,1,0);
    Source redundant;redundant.states={0x80000000u,4};redundant.links=coarse.links;
    redundant.pages.push_back({4,4,4,4});Filter reject_root;reject_root.denied_keys.insert({0,0,0,0});
    const auto c=cpu::select(coarse,{1,0,0,0},4,&reject_root);
    const auto p=cpu::select(redundant,{1,0,0,0},4,&reject_root);
    require(c.members==p.members&&c.boundaries==p.boundaries,
        "physical redundant splits changed canonical clip partition");

    Source deep;deep.states={0x80000000u};deep.links.assign(1,{});
    for(uint32_t level=0;level<17u;++level)
        deep.pages.push_back({level==16u?2u:0x80000000u|(level+1u),4u,4u,4u});
    Filter compatible;compatible.depth_limit=16u;
    bool incompatible=false;
    try{(void)cpu::select(deep,{0,1,0,1},4,&compatible);}
    catch(const std::runtime_error& failure){incompatible=std::string(failure.what()).find("canonical depth")!=std::string::npos;}
    require(incompatible,"nonuniform depth17 entered production-compatible predicate query");
    compatible.active=false;incompatible=false;
    try{(void)cpu::select(deep,{0,1,0,1},4,&compatible);}catch(const std::runtime_error&){incompatible=true;}
    require(incompatible,"inactive filter disabled canonical depth protection");
    deep.pages.back()[0]=4u; // The same physical depth17 folds to one legal root.
    const auto folded=cpu::select(deep,{0,0,0,0},4,&compatible);
    require(members(folded)==roots({0})&&folded.boundaries.empty(),
        "redundant physical depth17 was mistaken for incompatible canonical depth");
    Source repair;repair.states={0x80000000u};repair.links.assign(1,{});
    for(uint32_t level=0;level<31u;++level)
        repair.pages.push_back({level==30u?4u:0x80000000u|(level+1u),4u,4u,4u});
    compatible.physical_limit=30u;bool physical_rejected=false;
    try{(void)cpu::select(repair,{0,0,0,0},4,&compatible);}
    catch(const std::runtime_error& failure){physical_rejected=std::string(failure.what()).find("physical depth")!=std::string::npos;}
    require(physical_rejected,"physical depth31 exceeded the production decoder domain");

    const auto parity = [&](Source& input, const cpu::Key& start, const Filter& filter) {
        auto direct=cpu::select(input,start,4,&filter,nullptr,nullptr,true,false,
            cpu::detail::PageEdgeIndex::limit_bytes,nullptr,0u);
        auto candidate=cpu::select(input,start,4,&filter,nullptr,nullptr,true);
        require(candidate.members==direct.members && candidate.boundaries==direct.boundaries &&
                candidate.contours==direct.contours,"candidate pass changed exact ordered output");
        require(candidate.boundary_candidates_used && candidate.boundary_requery_members==0u,
            "admitted candidates ran the full second neighbor pass");
    };
    parity(ring,{0,0,0,0},direct_block);parity(ring,{0,0,0,0},clip);
    parity(ring,{1,0,0,0},clip);parity(fine,{1,0,0,0},leaf_clip);
    parity(mixed,{0,0,0,0},permissive);
    Source dense;dense.states={0x80000000u};dense.links.assign(1,{});dense.pages.clear();
    const auto tree=[&](auto&& self,uint32_t depth)->uint32_t {
        const auto id=uint32_t(dense.pages.size());dense.pages.push_back({});
        std::array<uint32_t,4> children{};
        for(uint32_t i=0;i<4u;++i)children[i]=depth==1u?(i==2u?2u:4u):self(self,depth-1u);
        dense.pages[id]=children;return 0x80000000u|id;
    };
    dense.states[0]=tree(tree,6u);
    cpu::Key corner{0u,0u,0u,6u};parity(dense,corner,permissive);
    const auto legacy=cpu::select(dense,corner,4,&permissive,nullptr,nullptr,true,false,
        cpu::detail::PageEdgeIndex::limit_bytes,nullptr,0u);
    const auto overflow=cpu::select(dense,corner,4,&permissive,nullptr,nullptr,true,false,
        cpu::detail::PageEdgeIndex::limit_bytes,nullptr,150000u);
    require(!overflow.boundary_candidates_used && overflow.boundary_candidate_peak_bytes>0u &&
        overflow.boundary_candidate_peak_bytes<=150000u && overflow.boundary_requery_members==overflow.members.size(),
        "candidate cap did not release partial storage and restore two-pass traversal");
    require(overflow.members==legacy.members && overflow.boundaries==legacy.boundaries && overflow.contours==legacy.contours,
        "candidate overflow changed exact ordered selection");

    const auto bounded_query=[&](uint64_t quota,uint64_t candidates) {
        Slic3r::SurfacePaintHostMemoryScope private_scope(quota);
        uint64_t peak=0u;bool used=false;uint64_t count=0u;
        {
            const auto result=cpu::select(dense,corner,4,&permissive,nullptr,nullptr,true,false,
                cpu::detail::PageEdgeIndex::limit_bytes,nullptr,candidates);
            require(result.members==legacy.members && result.boundaries==legacy.boundaries && result.contours==legacy.contours,
                "candidate output pressure changed the complete exact selection");
            peak=private_scope.peak_bytes;used=result.boundary_candidates_used;count=result.boundary_candidates;
        }
        require(private_scope.valid && private_scope.used_bytes==0u,"candidate fallback leaked its private quota");
        return std::array<uint64_t,3>{peak,uint64_t(used),count};
    };
    const auto old_peak=bounded_query(16ull<<20,0u);
    const auto candidate_peak=bounded_query(16ull<<20,cpu::detail::boundary_candidate_limit_bytes);
    require(candidate_peak[1]==1u && candidate_peak[0]>old_peak[0],"pressure fixture did not retain optional candidates");
    const auto limited=bounded_query((candidate_peak[0]+old_peak[0])/2u,cpu::detail::boundary_candidate_limit_bytes);
    require(limited[1]==0u && limited[2]==candidate_peak[2],
        "output admission did not release complete candidates and retry the exact second pass");

    // Force the actual charged edge allocation to compete with optional scratch.
    {
        Slic3r::SurfacePaintHostMemoryScope limited_scope(256ull<<10);
        {
            Slic3r::SurfacePaintHostVector<uint8_t> optional(200ull<<10);
            cpu::detail::PageEdgeIndex index;unsigned releases=0u;
            const auto* admitted=index.build(0u,4096u,[&](auto& edges) {
                for(uint32_t i=0;i<4096u;++i)edges.push_back({0u,i,0u,1u,0u});
            },[]{},[&] {
                ++releases;Slic3r::SurfacePaintHostVector<uint8_t>{}.swap(optional);return true;
            });
            require(releases==1u && admitted && admitted->size()==4096u && index.find(0u)==admitted,
                "optional boundary scratch displaced the existing neighbor index");
        }
        require(limited_scope.valid && limited_scope.used_bytes==0u,"index pressure leaked quota");
    }

    Source chain;constexpr uint32_t chain_count=12000u;
    chain.states.assign(chain_count,4u);chain.states.back()=2u;chain.links.assign(chain_count,{});
    for(uint32_t i=0;i<chain_count;++i)chain.join(i,1u,(i+1u)%chain_count,0u);
    const auto chain_query=[&](uint64_t quota,uint64_t candidates,bool reusable=false) {
        Slic3r::SurfacePaintHostMemoryScope private_scope(quota);
        {
            auto workspace=reusable?std::make_unique<cpu::detail::TraversalWorkspace>(chain):nullptr;
            const auto selected=cpu::select(chain,{0u,0u,0u,0u},4u,&permissive,nullptr,nullptr,true,false,
                cpu::detail::PageEdgeIndex::limit_bytes,workspace.get(),candidates);
            if(candidates!=0u)require(selected.boundary_candidate_retry,"mandatory growth did not exercise a clean retry");
            require(selected.members.size()==chain_count-1u && selected.boundaries.size()==2u && selected.contours.size()==2u,
                "first-pass memory pressure changed exact chain membership/contour");
        }
        require(private_scope.valid && private_scope.used_bytes==0u,"first-pass candidate retirement leaked quota");
        return private_scope.peak_bytes;
    };
    const auto mandatory_peak=chain_query(16ull<<20,0u);
    chain_query(mandatory_peak+1024u,cpu::detail::boundary_candidate_limit_bytes);
    chain_query(mandatory_peak+1024u,cpu::detail::boundary_candidate_limit_bytes,true);

    // An interrupted recursive summary carries an unfinished cycle sentinel;
    // retrying with a shared workspace must rebuild that summary safely.
    Source interrupted;interrupted.states={4u,2u,0x80000000u};interrupted.links.assign(3,{});
    interrupted.join(0,0u,1,0u);interrupted.join(0,1u,2,0u);
    interrupted.pages={{0x80000001u,4u,2u,4u},{4u,4u,2u,4u}};
    const auto complete_summary=cpu::select(interrupted,{0u,0u,0u,0u},4u,&permissive,nullptr,nullptr,true,false,
        cpu::detail::PageEdgeIndex::limit_bytes,nullptr,0u);
    interrupted.fail_group=1u;
    cpu::detail::TraversalWorkspace recursive_workspace(interrupted);
    const auto retried=cpu::select(interrupted,{0u,0u,0u,0u},4u,&permissive,nullptr,nullptr,true,false,
        cpu::detail::PageEdgeIndex::limit_bytes,&recursive_workspace);
    require(interrupted.group_failed && retried.boundary_candidate_retry &&
        retried.members==complete_summary.members && retried.boundaries==complete_summary.boundaries &&
        retried.contours==complete_summary.contours,"candidate retry reused an unfinished recursive summary");

    Source completed;(void)cpu::select(completed,{0,0,0,0},4,&permissive);
    Source cancelled;cancelled.cancel_at=completed.checks-1u;
    bool stopped=false;try{(void)cpu::select(cancelled,{0,0,0,0},4,&permissive);}
    catch(const std::runtime_error&){stopped=true;}
    require(stopped,"predicate traversal ignored cancellation");
    require(scope.valid,"predicate traversal ownership ledger invalid");
    std::cout<<"Predicate Core exact membership and final-set boundaries: passed\n";
    return 0;
}catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
