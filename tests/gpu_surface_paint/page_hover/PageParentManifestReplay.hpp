#pragma once
// Included after the production WORK Page fixture, inside its private namespace.
#include "PageParentLargeManifestReplay.hpp"
nlohmann::json page_parent_manifest_replay(GLuint work,GLuint publish)
{
    using Slic3r::GUI::page_parent_manifest_covers_baseline;
    const auto large=page_parent_large_manifest_regression::run(work,publish);
    BrushPageFillFixture fixture(work,publish);
    const auto origin=fixture.owner->current_page_baseline();
    fixture.brush(false);
    const auto baseline=fixture.owner->current_page_baseline();
    require(!page_parent_manifest_covers_baseline(origin,*baseline.archive),"receipt-free initial origin must retain the original render path");
    fixture.brush(true);
    const auto current=fixture.owner->current_page_baseline();
    require(page_parent_manifest_covers_baseline(baseline,*current.archive),"cumulative Page manifest must cover the frozen predecessor");
    require(!current.archive->canonical_source->has_compatibility_receipt(),"native Page-only origin must exercise the missing legacy identity case");
    size_t rejected=1;
    const auto reject=[&](auto mutate){
        auto changed=std::make_shared<GpuPaintWorkingPageArchive>(*current.archive);
        mutate(*changed);
        require(!page_parent_manifest_covers_baseline(baseline,*changed),"unsafe Page parent reuse admitted");++rejected;
    };
    reject([](auto& a){a.canonical_source.reset();});
    reject([](auto& a){a.canonical_origin_token=std::make_shared<const uint8_t>(0u);});
    reject([](auto& a){++a.source_root_count;});
    reject([](auto& a){++a.source_page_capacity;});
    reject([](auto& a){a.page_semantic_tree.reset();});
    reject([](auto& a){a.canonical_replaced_roots.clear();});
    reject([](auto& a){a.canonical_replaced_roots.push_back(a.canonical_replaced_roots.back());});
    reject([](auto& a){a.canonical_replaced_roots.front()=uint32_t(a.roots.size());});
    reject([](auto& a){a.roots[a.canonical_replaced_roots.front()].facet=UINT32_MAX;});
    reject([](auto& a){const auto i=a.canonical_replaced_roots[0],j=a.canonical_replaced_roots[1];
        const auto x=a.roots[i].facet,y=a.roots[j].facet;std::swap(a.roots[i].facet,a.roots[j].facet);
        auto directory=std::make_shared<GpuPaintArchiveRootDirectoryPage>(*a.root_directory[0]);
        std::swap((*directory)[x],(*directory)[y]);a.root_directory[0]=std::move(directory);});
    reject([](auto& a){GpuPaintArchiveRootTable roots;roots.push_back(a.roots[0]);a.roots=std::move(roots);});
    reject([](auto& a){a.canonical_replaced_roots.resize(65537u,0u);});
    reject([](auto& a){using Directory=GpuPaintArchiveRootTable::BlockDirectory;
        const_cast<Directory&>(a.roots.block_owners()).clear();});
    auto invalid=baseline;invalid.archive.reset();
    require(!page_parent_manifest_covers_baseline(invalid,*current.archive),"missing baseline archive admitted");++rejected;
    invalid=baseline;invalid.page_authority=false;
    require(!page_parent_manifest_covers_baseline(invalid,*current.archive),"CPU identity cannot authorize Page-native reuse");++rejected;
    require(fixture.owner->current_page_baseline().receipt==current.receipt&&
        page_parent_manifest_covers_baseline(baseline,*current.archive),"negative cases mutated retained Page metadata");
    return {{"passed",true},{"native_page_only_origin",true},{"positive_cases",1},{"rejections",rejected},
        {"frozen_changes",baseline.archive->canonical_replaced_roots.size()},
        {"current_changes",current.archive->canonical_replaced_roots.size()},
        {"large_same_page",large}};
}
