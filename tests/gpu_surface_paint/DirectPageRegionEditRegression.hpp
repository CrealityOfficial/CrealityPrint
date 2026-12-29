#pragma once
#include "slic3r/GUI/GpuSurfacePaint/Operations/PageRegionEditTask.hpp"
#include <iostream>

namespace direct_page_edit_regression {
using namespace Slic3r;
using namespace Slic3r::GUI;
inline void require(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
inline uint32_t state(const std::shared_ptr<const GpuPaintWorkingPageArchive>& value,
    SurfacePaintCellKey key, uint32_t fallback = 1)
{
    GpuPaintArchiveReadCursor reader(*value);
    auto node = value->root(key.facet_id) ? value->root(key.facet_id)->node : GpuPaintArchiveNode{fallback,1,UINT32_MAX,0};
    for (unsigned depth=0; (node[1]&7u)==3u; ++depth) {
        require(depth < key.level, "expected a uniform selected cell");
        GpuPaintArchivePage page;
        require(reader.read_query_page(node[2],page) && page[17]==node[3], "invalid edited Page");
        const unsigned child=unsigned((key.child_path>>(2*depth))&3u);
        std::copy_n(page.begin()+4*child,4,node.begin());
    }
    return node[0];
}
inline void run()
{
    const auto original=CanonicalPageSource::create_default(3,SurfacePaintState(1));
    require(bool(original),"default edit fixture");
    const auto cancel=std::make_shared<std::atomic<bool>>(false);
    GpuPaintRegionEdit edit; edit.validated_source_facets=3;
    edit.cells={{{0,2,1},2},{{1,0,0},3}};
    GpuPaintPageRegionEditStats stats;
    auto painted=gpu_paint_edit_page_region(original,1,edit,cancel,stats);
    require(bool(painted),"direct Page edit rejected valid members");
    require(state(painted,{0,2,1})==2 && state(painted,{1,0,0})==3,"direct Page edit did not change exact selected cells");
    require(state(painted,{0,2,5})==1 && state(painted,{2,0,0})==1 && state(original,{0,0,0})==1,"direct Page edit changed unselected/predecessor cells");
    edit.cells={{{0,1,0},4},{{0,1,1},4},{{0,1,2},4},{{0,1,3},4}};
    auto folded=gpu_paint_edit_page_region(painted,1,edit,cancel,stats);
    require(folded && state(folded,{0,0,0})==4 && folded->root(0)->node[2]==UINT32_MAX,"full selection must collapse mixed root");
    require(stats.new_pages==0,"full root selection unnecessarily visited its descendants");
    const auto rejects=[&](const char* why) { bool failed=false;try{gpu_paint_edit_page_region(painted,1,edit,cancel,stats);}catch(...){failed=true;}require(failed,why); };
    edit.cells.push_back({{0,1,0},4});rejects("late overlapping member accepted");
    edit.cells={{{3,0,0},2}};rejects("out of range member accepted");
    edit.cells={{{0,0,0},255}};rejects("invalid target accepted");
    edit.cells={{{0,2,1},2}};cancel->store(true);rejects("cancelled Page edit continued");cancel->store(false);
    edit.cells={{{0,2,1},3}};
    {
        SurfacePaintHostMemoryScope scope(1);
        rejects("Page edit bypassed private budget");
        require(scope.valid && scope.used_bytes==0,"failed Page edit leaked private charges");
    }
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
    require(GpuPaintWorkingPageArchive::prepare_cold_history({painted},{},cold),"cold edit fixture");
    edit.cells={{{0,2,5},4}};
    auto from_cold=gpu_paint_edit_page_region(cold.front(),1,edit,cancel,stats);
    require(from_cold && state(from_cold,{0,2,1})==2 && state(from_cold,{0,2,5})==4,"cold Page edit lost prior painting");
    // Default/erase state zero is also used by non-MMU Page channels. Recolor
    // one subcell through enforcer, blocker and erase without changing siblings.
    const auto blank=CanonicalPageSource::create_default(3,SurfacePaintState(0));
    auto non_mmu=blank;
    for (uint32_t value : {1u,2u,0u}) {
        edit.cells={{{0,2,1},value}};
        const auto prior=non_mmu;
        const auto prior_state=state(prior,{0,2,1},0);
        non_mmu=gpu_paint_edit_page_region(prior,0,edit,cancel,stats);
        require(state(non_mmu,{0,2,1},0)==value && state(non_mmu,{0,2,5},0)==0 &&
            state(non_mmu,{2,0,0},0)==0 && state(prior,{0,2,1},0)==prior_state,
            "default-zero Page edit changed siblings or predecessor");
    }
    require(non_mmu->root(0) && non_mmu->root(0)->node[2]==UINT32_MAX,
        "erasing the last colored subcell did not fold back to default");
    // Exhaustive small-grid oracle across several successive revisions. Morton
    // iteration is independent of the editor's recursive walk and tree folding.
    auto grid = original;
    std::array<uint32_t,256> expected{}; expected.fill(1);
    const auto path_from_index=[](uint32_t i) {
        uint64_t path=0;
        for(unsigned d=0;d<4;++d) path|=uint64_t((i>>(2*(3-d)))&3u)<<(2*d);
        return path;
    };
    for (unsigned round=0;round<7;++round) {
        const auto previous_expected=expected;
        edit.cells.clear();
        for(uint32_t i=0;i<256;++i) if((i*17+round*31)%11<6) {
            const uint32_t color=2+(i+round)%4;
            edit.cells.push_back({{0,4,path_from_index(i)},color}); expected[i]=color;
        }
        const auto previous=grid;
        grid=gpu_paint_edit_page_region(grid,1,edit,cancel,stats);
        for(uint32_t i=0;i<256;++i)
            require(state(grid,{0,4,path_from_index(i)})==expected[i],"Page edit changed wrong grid cell");
        for(uint32_t i=0;i<256;++i)
            require(state(previous,{0,4,path_from_index(i)})==previous_expected[i],"Page edit mutated frozen predecessor");
    }
    // Task receipt, revision rejection, no-change and private-budget rejection
    // use exactly the producer called by the GUI worker.
    SurfacePaintRevision revision; revision.mesh_revision=1; revision.domain_revision=1;
    const auto baseline=GpuPaintCanonicalPageBaseline::from_implicit_default(original,revision);
    require(baseline.valid(),"Page task baseline invalid");
    edit.base_revision=revision;edit.cells={{{0,2,1},2}};
    auto target=revision;target.commit_revision=1;target.stroke_id=1;
    auto candidate=gpu_paint_prepare_page_region_edit(baseline,edit,target,cancel);
    require(candidate.status==GpuPaintTerminalPageCandidateStatus::Prepared && candidate.receipt &&
        state(candidate.receipt->archive(),{0,2,1})==2,"Page task did not qualify candidate");
    edit.cells={{{0,0,0},1}};
    auto unchanged=gpu_paint_prepare_page_region_edit(baseline,edit,target,cancel);
    require(unchanged.status==GpuPaintTerminalPageCandidateStatus::NoChange && !unchanged.receipt,"no-change Page task changed authority");
    {
        SurfacePaintHostMemoryScope enclosing(1024u*1024u);
        const auto nested=gpu_paint_prepare_page_region_edit(baseline,edit,target,cancel);
        require(nested.status==GpuPaintTerminalPageCandidateStatus::NoChange &&
            enclosing.valid && enclosing.used_bytes==0,"Page task leaked borrowed member reservation to parent scope");
        cancel->store(true);
        const auto rejected=gpu_paint_prepare_page_region_edit(baseline,edit,target,cancel);
        cancel->store(false);
        require(rejected.status==GpuPaintTerminalPageCandidateStatus::Rejected &&
            enclosing.valid && enclosing.used_bytes==0,"rejected Page task leaked borrowed member reservation");
    }
    edit.cells={{{0,2,1},2}};
    auto denied=gpu_paint_prepare_page_region_edit(baseline,edit,target,cancel,1);
    require(denied.status==GpuPaintTerminalPageCandidateStatus::Rejected && !denied.receipt &&
        state(original,{0,0,0})==1,"denied Page task exposed candidate");
    ++edit.base_revision.commit_revision;
    auto stale=gpu_paint_prepare_page_region_edit(baseline,edit,target,cancel);
    require(stale.status==GpuPaintTerminalPageCandidateStatus::Rejected && !stale.receipt,"stale Page task admitted");
    // A large immutable stream must be consumed without a second member table.
    // Cancellation in its middle must discard even the already processed prefix.
    struct DenseMembers final : GpuPaintRegionCellSource {
        std::shared_ptr<std::atomic<bool>> cancellation;
        size_t size() const noexcept override { return 1u<<20; }
        uint64_t retained_bytes() const noexcept override { return sizeof(*this); }
        GpuPaintRegionCell at(size_t i) const override {
            if(cancellation && i==1023) cancellation->store(true);
            uint64_t path=0;
            for(unsigned d=0;d<10;++d) path|=uint64_t((i>>(2*(9-d)))&3u)<<(2*d);
            return {{0,10,path},2};
        }
    };
    auto dense=std::make_shared<DenseMembers>();
    edit.cells.clear();edit.member_source=dense;edit.base_revision=revision;
    const auto dense_result=gpu_paint_prepare_page_region_edit(baseline,edit,target,cancel);
    require(dense_result.status==GpuPaintTerminalPageCandidateStatus::Prepared &&
        dense_result.stats.members==dense->size() && dense_result.stats.intervals==1 &&
        dense_result.stats.new_pages==0 && state(dense_result.receipt->archive(),{0,0,0})==2,
        "dense stream did not coalesce to the exact root");
    dense->cancellation=cancel;
    const auto cancelled=gpu_paint_prepare_page_region_edit(baseline,edit,target,cancel);
    require(cancelled.status==GpuPaintTerminalPageCandidateStatus::Rejected && !cancelled.receipt &&
        cancelled.stats.members>0 && cancelled.stats.members<dense->size() && state(original,{0,0,0})==1,
        "mid-stream cancellation exposed a Page prefix");
    cancel->store(false);
    // Repeated sliver patterns must share immutable output subtrees. A tree
    // with half a million isolated leaves has only ten distinct Page patterns.
    struct AlternatingMembers final : GpuPaintRegionCellSource {
        size_t size() const noexcept override { return 1u<<19; }
        uint64_t retained_bytes() const noexcept override { return sizeof(*this); }
        GpuPaintRegionCell at(size_t i) const override {
            uint64_t path=0;
            for(unsigned d=0;d<10;++d) path|=uint64_t(((2*i)>>(2*(9-d)))&3u)<<(2*d);
            return {{0,10,path},2};
        }
    };
    edit.member_source=std::make_shared<AlternatingMembers>();
    const auto patterned=gpu_paint_prepare_page_region_edit(baseline,edit,target,cancel,8u*1024u*1024u);
    require(patterned.status==GpuPaintTerminalPageCandidateStatus::Prepared && patterned.receipt &&
        patterned.stats.new_pages<=16,"repeated Page patterns exhausted the bounded editor");
    require(state(patterned.receipt->archive(),{0,10,0})==2 &&
        state(patterned.receipt->archive(),{0,10,uint64_t(1)<<18})==1 &&
        state(patterned.receipt->archive(),{0,10,uint64_t(2)<<18})==2,"shared Page pattern changed selection");
    edit.member_source.reset();edit.cells={{{0,10,0},3}};
    const auto isolated=gpu_paint_edit_page_region(patterned.receipt->archive(),1,edit,cancel,stats);
    require(state(isolated,{0,10,0})==3 && state(isolated,{0,10,uint64_t(2)<<18})==2 &&
        state(patterned.receipt->archive(),{0,10,0})==2,"later edit mutated a shared Page subtree");
    std::cout<<"Direct Page region edit regressions passed\n";
}
}
