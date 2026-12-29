#include "../hierarchy/CpuPageSeed.hpp"
#include "../hierarchy/CpuPageClip.hpp"
#include <cmath>
#include <iostream>
#include <limits>
#include <vector>

using namespace Slic3r::GUI;
namespace candidate = Slic3r::GUI::PageHoverTest::cpu_sparse;

static void require(bool value, const char* reason)
{ if (!value) throw std::runtime_error(reason); }

struct Fixture final : candidate::Source {
    uint32_t state = 4u;
    GpuPaintSparseRootLink root;
    std::vector<GpuPaintSparseChildBlock> pages;
    std::vector<GpuPaintSparsePoolSlot> slots;
    bool cancelled = false;
    uint32_t checks = 0;
    uint32_t facets() const override { return 1u; }
    uint32_t group_count() const override { return uint32_t(pages.size()); }
    static uint32_t token(const GpuPaintSparseNode& node) {
        return (node.tag & 7u) == 1u ? node.state : 0x80000000u | node.child.slot;
    }
    uint32_t root_token(uint32_t facet) override {
        require(facet == 0u, "fixture root range");
        return (root.tag & 7u) == 1u ? state : 0x80000000u | root.child.slot;
    }
    std::array<uint32_t,4> children(uint32_t page) override {
        const auto& block = pages.at(page);
        return {token(block.children[0]),token(block.children[1]),
                token(block.children[2]),token(block.children[3])};
    }
    candidate::Link neighbor(uint32_t,uint32_t) override { return {}; }
    void check() override { ++checks; if (cancelled) throw std::runtime_error("cancelled seed"); }
    uint32_t tree(uint32_t depth, uint32_t chain = 4u) {
        const auto index = uint32_t(pages.size());
        pages.emplace_back(); slots.emplace_back();
        slots[index].generation = 1u; slots[index].state = 3u;
        for (uint32_t child=0u; child<4u; ++child) {
            GpuPaintSparseNode node;
            node.state = child + 1u;
            if (depth > 1u && (chain == 4u || child == chain)) {
                node.tag = 3u;
                node.child = {tree(depth - 1u,chain),1u};
            }
            pages[index].children[child] = node;
        }
        return index;
    }
    void mixed(uint32_t depth,uint32_t chain=4u) {
        root.tag=3u; root.child={tree(depth,chain),1u};
    }
    void compare(const std::array<float,3>& bary) {
        const auto actual = candidate::page_hit(*this,0u,bary);
        GpuPaintSparseCpuLookupView view;
        view.root_states=&state; view.root_state_count=1u;
        view.root_links=&root; view.root_link_count=1u;
        view.child_blocks=pages.data(); view.child_block_count=pages.size();
        view.pool_slots=slots.data(); view.pool_slot_count=slots.size();
        GpuPaintSparseLookupProbe probe;
        GpuPaintSparseLookupResult expected;
        require(gpu_paint_sparse_make_lookup_probe(0u,bary,31u,probe) &&
            gpu_paint_sparse_lookup_reference(view,probe,expected),"production lookup rejected valid seed");
        require(actual.key == candidate::Key{0u,expected.path_lo,expected.path_hi,expected.level} &&
            actual.material == expected.state,"Page hit differs from production lookup path/material");
        candidate::Key leaf{0u, expected.path_lo, expected.path_hi, expected.level};
        require(candidate::page_seed_contains(leaf, 0u, bary), "hover missed reference lookup leaf");
        require(!candidate::page_seed_contains(leaf, 1u, bary), "hover matched a different facet");
        for (uint32_t depth = leaf[3]; depth != 0u; --depth) {
            const uint32_t path_word = 1u + (depth - 1u) / 16u;
            const uint32_t shift = 2u * ((depth - 1u) % 16u);
            leaf[path_word] ^= 1u << shift;
            require(!candidate::page_seed_contains(leaf, 0u, bary), "hover matched sibling across edge");
            leaf[path_word] &= ~(3u << shift);
            --leaf[3];
            require(candidate::page_seed_contains(leaf, 0u, bary), "hover missed homogeneous ancestor");
        }
    }
};

template<class Range> static auto red_member(const Range& members,uint32_t root,const std::array<float,3>& bary)
{
    struct Selected {const Range& members;std::array<candidate::Selection::Ancestor,0> ancestors;};
    return candidate::frozen_selection_member(Selected{members,{}},root,bary);
}

int main() try {
    const std::array<double,3> lo{{-1.,-2.,-3.}},hi{{1.,2.,3.}};
    const float radius=std::sqrt(14.f);
    require(!candidate::clip_may_remove_geometry({0.f,1.f,0.f,-radius},lo,hi),
        "zero-ratio finite production plane should contain the whole model");
    require(!candidate::clip_may_remove_geometry({0.f,2.f,0.f,-2.f*radius},lo,hi),
        "transformed outside plane should remain equivalent to no clip");
    require(!candidate::clip_may_remove_geometry({0.f,0.f,0.f,0.f},lo,hi),"inactive clip rejected");
    require(candidate::clip_may_remove_geometry({0.f,1.f,0.f,0.f},lo,hi),"intersecting clip accepted");
    require(candidate::clip_may_remove_geometry({0.f,1.f,0.f,5.f},lo,hi),"fully removed model accepted");
    require(candidate::clip_may_remove_geometry({0.f,1.f,0.f,-2.f},lo,hi),"tangent plane lacks conservative margin");
    require(candidate::clip_may_remove_geometry({0.f,1.f,0.f,-std::nextafter(2.f,3.f)},lo,hi),
        "near-tangent float rounding was treated as proven no clip");
    require(candidate::clip_may_remove_geometry({0.f,1.f,0.f,std::numeric_limits<float>::quiet_NaN()},lo,hi),
        "nonfinite clip accepted");
    Fixture uniform; uniform.compare({1.f,0.f,0.f});
    Fixture tree; tree.mixed(4u);
    for (auto bary : {std::array<float,3>{1.f,0.f,0.f},{0.f,1.f,0.f},{0.f,0.f,1.f},
                     {.5f,.5f,0.f},{.5f,0.f,.5f},{0.f,.5f,.5f},{.25f,.25f,.5f},
                     {.25f,.5f,.25f},{.5f,.25f,.25f},{.375f,.3125f,.3125f}})
        tree.compare(bary);
    for (float value : {std::nextafter(.5f,0.f),.5f,std::nextafter(.5f,1.f)}) {
        tree.compare({1.f-value,value,0.f});
        tree.compare({1.f-value,0.f,value});
    }
    std::vector<candidate::Key> selected;
    for(uint32_t path=0;path<256u;++path)if(path%5u!=0u)selected.push_back({0u,path,0u,4u});
    selected.push_back({2u,0u,0u,0u});
    std::sort(selected.begin(),selected.end(),candidate::detail::canonical_key_less);
    const auto lookup=[&](const std::array<float,3>& bary) {
        const auto physical=candidate::page_hit(tree,0u,bary);
        const bool included=std::find(selected.begin(),selected.end(),physical.key)!=selected.end();
        const auto member=red_member(selected,0u,bary);
        require(bool(member)==included && (!member || *member==physical.key),
            "completed selection lookup differs from physical Page midpoint tie");
        require(!red_member(selected,1u,bary),"completed selection lookup crossed a missing source face");
        require(red_member(selected,2u,bary)==candidate::Key{2u,0u,0u,0u},
            "completed selection lookup missed a coarser canonical member");
    };
    for(const auto bary:{std::array<float,3>{1.f,0.f,0.f},{0.f,1.f,0.f},{0.f,0.f,1.f},
        {.5f,.5f,0.f},{.5f,0.f,.5f},{0.f,.5f,.5f},{.25f,.25f,.5f}})lookup(bary);
    uint32_t random=0x513027u;
    constexpr uint32_t d=kGpuPaintSparseLookupBarycentricDenominator;
    for (uint32_t i=0u;i<2000u;++i) {
        random=random*1664525u+1013904223u; const uint32_t y=random%(d+1u);
        random=random*1664525u+1013904223u; const uint32_t z=random%(d-y+1u);
        const std::array<float,3> bary{float(d-y-z)/float(d),float(y)/float(d),float(z)/float(d)};
        tree.compare(bary);lookup(bary);
    }
    Fixture deep; deep.mixed(31u,1u); deep.compare({0.f,1.f,0.f});
    const auto hit=candidate::page_hit(deep,0u,{0.f,1.f,0.f});
    require(hit.key[3]==31u && hit.key[2]!=0u,"deep seed did not exercise high path bits");
    const std::array<candidate::Key,1> deep_members{hit.key};
    require(red_member(deep_members,0u,{0.f,1.f,0.f})==hit.key,
        "completed lookup lost depth31 high path bits");
    const auto reject=[&](const std::array<float,3>& bary) {
        bool denied=false; try {(void)candidate::page_hit(tree,0u,bary);} catch(const std::runtime_error&){denied=true;}
        require(denied,"invalid or cancelled seed was accepted");
    };
    reject({std::numeric_limits<float>::quiet_NaN(),0.f,1.f});
    reject({-.01f,.5f,.51f}); reject({.5f,.5f,.5f});
    tree.cancelled=true; reject({.5f,.5f,0.f}); tree.cancelled=false;
    Fixture cycle; cycle.mixed(1u); cycle.pages[0].children[1].tag=3u;
    cycle.pages[0].children[1].child={0u,1u};
    bool denied=false;try{(void)candidate::page_hit(cycle,0u,{0.f,1.f,0.f});}
    catch(const std::runtime_error&){denied=true;}
    require(denied,"unresolved mixed seed exceeded depth without rejection");
    std::cout << "Page seed production lookup parity: passed\n";
    return 0;
} catch(const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
