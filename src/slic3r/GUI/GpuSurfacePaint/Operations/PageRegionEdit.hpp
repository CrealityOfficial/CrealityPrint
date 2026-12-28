#pragma once
#include "RegionEdit.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "../Archive/CanonicalPageSource.hpp"
#include <stdexcept>

namespace Slic3r::GUI {
struct GpuPaintPageRegionEditStats { uint64_t members=0, intervals=0, visited_nodes=0, new_pages=0, reused_pages=0, changed_roots=0; };
// An immutable exact selection is a sorted stream of disjoint depth-16
// intervals. Coalesce it as it is consumed, without a second member array or
// a table sized to the mesh. COW only the affected tree paths; publication is
// deliberately outside this producer.
namespace page_region_edit_detail {
struct Cancelled : std::exception {};
inline void checkpoint(const std::shared_ptr<std::atomic<bool>>& cancel)
{
    if (cancel && cancel->load(std::memory_order_relaxed)) throw Cancelled{};
    const auto used=surface_paint_host_memory().stats();
    const auto budget=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),used.used_bytes);
    if (budget.headroom_bytes<65536u || used.used_bytes>=std::min(used.limit_bytes,budget.limit_bytes))
        throw SurfacePaintHostMemoryExceeded{};
}
class Editor {
    struct Interval { uint32_t facet=0, target=0; uint64_t lo=0, end=0; };
    const GpuPaintWorkingPageArchive& m_base;
    const GpuPaintRegionEdit& m_edit;
    const std::shared_ptr<std::atomic<bool>>& m_cancel;
    GpuPaintPageRegionEditStats& m_stats;
    GpuPaintArchiveReadCursor m_reader;
    // Bounded interning of newly produced immutable subtrees. Compare all
    // child words on a hash hit; collisions only reduce reuse. Addresses and
    // generations are part of that comparison and never rewritten here.
    SurfacePaintHostVector<uint32_t> m_pages_by_hash;
    size_t m_next=0;
    std::optional<Interval> m_peek, m_current, m_previous;
    Interval read()
    {
        if ((m_next&1023u)==0u && m_cancel && m_cancel->load(std::memory_order_relaxed)) throw Cancelled{};
        if ((m_next&65535u)==0u) checkpoint(m_cancel);
        const auto cell=m_edit.cell_at(m_next++);
        GpuPaintRegionInterval range;
        if (cell.key.facet_id>=m_base.source_root_count || !surface_paint_state_code_is_valid(cell.target) ||
            !gpu_paint_region_key_interval(cell.key,range)) throw std::runtime_error("invalid Page fill member");
        Interval next{cell.key.facet_id,cell.target,range.lo,uint64_t(range.hi)+1u};
        if (m_previous && (next.facet<m_previous->facet ||
            (next.facet==m_previous->facet && next.lo<m_previous->end)))
            throw std::runtime_error("unordered/overlapping Page fill members");
        m_previous=next; ++m_stats.members; return next;
    }
    void advance()
    {
        m_current.reset();
        if(m_peek){m_current=m_peek;m_peek.reset();}
        else if (m_next<m_edit.cell_count()) m_current=read();
        if (!m_current) return;
        ++m_stats.intervals;
        // A uniform root permits every red descendant address. A mixed root
        // must consume each selected address through its actual active children.
        const auto root=m_base.root(m_current->facet);
        if(root && (root->node[1]&7u)==3u)return;
        while(m_next<m_edit.cell_count()) {
            const auto next=read();
            if(next.facet==m_current->facet && next.target==m_current->target && next.lo==m_current->end)
                m_current->end=next.end;
            else {m_peek=next;break;}
        }
    }
    static GpuPaintArchiveNode leaf(uint32_t value) {return {value,1u,UINT32_MAX,0u};}
    GpuPaintArchiveNode visit(const GpuPaintArchiveNode& old, uint32_t facet, unsigned depth,
        uint64_t lo, uint64_t end)
    {
        if ((++m_stats.visited_nodes&1023u)==0u) checkpoint(m_cancel);
        if (!m_current || m_current->facet!=facet || m_current->lo>=end) return old;
        if (m_current->end<=lo) throw std::runtime_error("unconsumed Page fill interval");
        if (m_current->lo<=lo && m_current->end>=end) {
            const auto target=leaf(m_current->target);
            if (m_current->end==end) advance();
            return target;
        }
        if (depth>=kSurfacePaintMaxLevel) throw std::runtime_error("Page fill depth exceeded");
        if(!gpu_paint_sparse_node_tag_valid(old[1]))throw std::runtime_error("invalid Page fill node tag");
        const auto split=gpu_paint_sparse_subdivision(old[1]);
        const auto arity=surface_paint_subdivision_child_count(split);
        const bool mixed=(old[1]&7u)==3u;
        GpuPaintArchivePage page{};
        if (mixed) {
            const bool read = m_reader.read_query_page(old[2],page);
            if (!read) m_reader.rethrow_read_allocation_failure();
            if (!read || page[17]!=old[3] || (page[18]&7u)!=3u || !gpu_paint_archive_padding_valid(page,split))
                throw std::runtime_error("invalid Page fill source");
        } else {
            if ((old[1]&7u)!=1u || !surface_paint_state_code_is_valid(old[0]))
                throw std::runtime_error("invalid Page fill leaf");
            for (unsigned c=0;c<4;++c) std::copy(old.begin(),old.end(),page.begin()+4*c);
        }
        const uint64_t step=(end-lo)/4u;
        bool changed=false, uniform=true;
        uint32_t state=UINT32_MAX;
        for (unsigned c=0;c<arity;++c) {
            GpuPaintArchiveNode child;std::copy_n(page.begin()+4*c,4,child.begin());
            const auto next=visit(child,facet,depth+1,lo+c*step,lo+(c+1)*step);
            changed=changed || next!=child;
            uniform=uniform && (next[1]&7u)==1u && (c==0 || next[0]==state);
            state=next[0];std::copy(next.begin(),next.end(),page.begin()+4*c);
        }
        if(arity<4 && m_current && m_current->facet==facet && m_current->lo<end)
            throw std::runtime_error("unconsumed inactive Page fill address");
        if (uniform) return leaf(state);
        if (!changed) return old;
        if (m_pages_by_hash.empty()) m_pages_by_hash.assign(size_t(1u)<<18u,UINT32_MAX);
        uint32_t hash=2166136261u;
        for (unsigned word=0;word<16;++word) {
            hash=(hash^page[word])*16777619u;
            hash^=hash>>16u;
        }
        auto& cached=m_pages_by_hash[hash&(m_pages_by_hash.size()-1u)];
        if (cached!=UINT32_MAX && std::equal(page.begin(),page.begin()+16,input.pages[cached].begin())) {
            ++m_stats.reused_pages;
            return {255u,gpu_paint_sparse_mixed_tag(split),input.base_page_capacity+cached,1u};
        }
        const uint64_t slot=uint64_t(input.base_page_capacity)+input.pages.size();
        if (slot>=UINT32_MAX) throw std::runtime_error("Page fill address capacity");
        page[16]=UINT32_MAX;page[17]=1u;page[18]=3u;page[19]=0u;
        input.pages.push_back(page);
        cached=uint32_t(input.pages.size()-1u);
        m_stats.new_pages=input.pages.size();
        return {255u,gpu_paint_sparse_mixed_tag(split),uint32_t(slot),1u};
    }
public:
    GpuPaintArchiveInput input;
    Editor(const GpuPaintWorkingPageArchive& base,const GpuPaintRegionEdit& edit,
        const std::shared_ptr<std::atomic<bool>>& cancel,GpuPaintPageRegionEditStats& stats)
        :m_base(base),m_edit(edit),m_cancel(cancel),m_stats(stats),m_reader(base) {}
    void run(uint32_t default_state)
    {
        checkpoint(m_cancel);
        if (m_edit.cell_count()>kGpuPaintRegionMaxSelectedCells || !surface_paint_state_code_is_valid(default_state))
            throw std::runtime_error("Page fill input capacity");
        const uint64_t capacity=uint64_t(m_base.source_page_capacity)+m_base.page_capacity();
        if (capacity>=UINT32_MAX) throw std::runtime_error("Page fill base capacity");
        input.base_page_capacity=uint32_t(capacity);
        advance();
        while (m_current) {
            const uint32_t facet=m_current->facet;
            const auto* root=m_base.root(facet);
            const auto before=root?root->node:leaf(default_state);
            const auto after=visit(before,facet,0,0,uint64_t(1)<<32u);
            if (after!=before) { input.facets.push_back(facet);input.roots.push_back(after); }
        }
        m_stats.new_pages=input.pages.size();m_stats.changed_roots=input.roots.size();
    }
};
}
inline std::shared_ptr<const GpuPaintWorkingPageArchive> gpu_paint_edit_page_region(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& base, uint32_t default_state,
    const GpuPaintRegionEdit& edit, const std::shared_ptr<std::atomic<bool>>& cancel,
    GpuPaintPageRegionEditStats& stats, GpuPaintArchivePrepareReport* out_report = nullptr)
{
    stats={};
    if (!base) throw std::runtime_error("Page fill missing frozen archive");
    GpuPaintArchivePrepareOptions options;
    options.addressing=GpuPaintArchiveAddressing::BlockPaged;
    options.max_workers=1;options.cancel=cancel;
    GpuPaintArchivePrepareReport local_report;
    auto& report = out_report ? *out_report : local_report;
    std::shared_ptr<const GpuPaintWorkingPageArchive> result;
    {
        // Release traversal scratch before the private layout repair overlaps
        // its candidate with the immutable predecessor under the same quota.
        page_region_edit_detail::Editor editor(*base,edit,cancel,stats);
        editor.run(default_state);
        page_region_edit_detail::checkpoint(cancel);
        if (editor.input.facets.empty()) return base;
        std::vector<GpuPaintArchiveInput> inputs;inputs.push_back(std::move(editor.input));
        result=GpuPaintWorkingPageArchive::prepare(base,base->source_root_count,base->source_page_capacity,std::move(inputs),options,&report);
    }
    page_region_edit_detail::checkpoint(cancel);
    if (result) {
        const auto started = PaintProfiling::timestamp_us();
        const uint64_t before_blocks = result->blocks.size();
        const uint32_t before_root_blocks = result->max_root_block_references;
        const bool needs_repair = std::any_of(result->checkpoint_changed_root_indices.begin(),
            result->checkpoint_changed_root_indices.end(), [&](uint32_t index) {
                const auto& root = result->roots[index];
                return root.blocks && root.blocks->size() > result->root_locality_target(root);
            });
        if (needs_repair) {
            auto repaired = GpuPaintWorkingPageArchive::repair_prefetched_layout(result, options, nullptr, &report);
            page_region_edit_detail::checkpoint(cancel);
            result = std::move(repaired);
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_fill_layout result=" << (!result ? "rejected" : needs_repair ? "repaired" : "unchanged")
                << " base_commit_revision=" << edit.base_revision.commit_revision
                << " archive_blocks_before=" << before_blocks
                << " archive_blocks_after=" << (result ? result->blocks.size() : 0u)
                << " max_root_blocks_before=" << before_root_blocks
                << " max_root_blocks_after=" << (result ? result->max_root_block_references : 0u)
                << " default_cache_blocks=" << kGpuPaintArchiveWorkingCacheBlocks
                << " default_pin_limit_blocks=" << kGpuPaintArchiveWorkingPinGuarantee
                << " reason=" << gpu_paint_archive_prepare_failure_name(report.failure)
                << " failure_stage=" << report.stage
                << " memory_domain=" << surface_paint_host_memory_rejection_name(report.memory_rejection.kind)
                << " memory_used_bytes=" << report.memory_rejection.used_bytes
                << " memory_limit_bytes=" << report.memory_rejection.limit_bytes
                << " memory_requested_bytes=" << report.memory_rejection.requested_bytes
                << " elapsed_us=" << PaintProfiling::timestamp_us() - started
                << " previous_painting_retained=1";
        });
    }
    if (!result) {
        if (report.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::PrivateScope)
            throw SurfacePaintHostMemoryScopeExceeded(report.memory_rejection);
        if (report.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::HostBudget)
            throw SurfacePaintHostMemoryExceeded(report.memory_rejection);
        throw std::runtime_error("Page fill archive preparation failed");
    }
    return result;
}
}
