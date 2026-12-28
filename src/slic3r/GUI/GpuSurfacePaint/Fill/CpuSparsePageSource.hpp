#pragma once
#include "../Rendering/CompactSubdivision.hpp"
#include "CpuSparseCore.hpp"
#include "GranularPageReader.hpp"
#include "PageQueryCheckpoint.hpp"
#include "PageFillTopology.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalStoreValue.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include <chrono>
#include <memory>

namespace Slic3r::GUI::PageFill::cpu_sparse {
// Read-only current Page authority. Physical (address,generation) pairs are
// registered lazily; neither addresses nor the mesh index a dense leaf table.
// The caller's bounded Host scope must encompass construction and selection,
// and close before transferring the selected result to an external owner.
class PageSource final : public Source {
public:
    using Progress = void (*)(void*);
    // Inclusive nested costs: root/node/neighbor contain check; check
    // contains authority and memory. Page includes granular checkpoints during read_page. Costs overlap.
    struct Costs {
        uint64_t check_calls=0,check_ns=0,authority_calls=0,authority_ns=0;
        uint64_t memory_calls=0,memory_ns=0,page_calls=0,page_ns=0;
        uint64_t root_calls=0,root_ns=0,node_calls=0,node_ns=0,neighbor_calls=0,neighbor_ns=0;
        // Millions of checkpoints can make clock instrumentation dominate a query.
        // Calls-only observation preserves work counters without adding two clocks per step.
        bool timing = true;
    };
    static constexpr uint32_t memo_capacity_entries=131072u;
    static constexpr uint64_t memo_storage_bytes=uint64_t(memo_capacity_entries)*sizeof(std::array<uint32_t,5>)+32u;
    static constexpr uint64_t host_limit_bytes = uint64_t(128) << 20;
    static constexpr uint64_t source_cache_limit_bytes = uint64_t(16) << 20;
    PageSource(GpuPaintCanonicalStoreOwner& owner, const SurfacePaintFacetTopology& topology,
        Progress progress = nullptr, void* context = nullptr, Costs* costs = nullptr,
        uint32_t cache_blocks = 8u, uint32_t validation_batch = 1u, bool memoized_children = false, uint32_t encoding_pages = 0u,
        bool diagnostics = true,
        QueryDeadline::Clock::time_point absolute_deadline = QueryDeadline::Clock::time_point::max(),
        uint64_t caller_host_limit_bytes = host_limit_bytes)
        : m_owner(owner), m_topology(topology), m_baseline(capture_baseline(owner)),
          m_reader(*m_baseline.archive,checked_cache_blocks(cache_blocks,memoized_children)), m_progress(progress), m_context(context),
          m_costs(costs), m_validation_batch(checked_validation_batch(validation_batch)), m_encoding_pages(encoding_pages),
          m_deadline(m_started,absolute_deadline), m_host_limit_bytes(caller_host_limit_bytes)
    {
        static_assert(uint64_t(48u)*(uint64_t(kGpuPaintArchivePagesPerBlock)*sizeof(GpuPaintArchivePage)+32u) <= source_cache_limit_bytes);
        detail::require(encoding_pages==0u || ((encoding_pages==4096u || encoding_pages==64u || encoding_pages==1u) &&
            cache_blocks==32u && validation_batch==256u && memoized_children),"CPU sparse Page encoding options");
        if(encoding_pages) detail::require(GranularPageReader::max_cache_bytes(encoding_pages)+memo_storage_bytes<=
            source_cache_limit_bytes,"CPU sparse Page granular content budget");
        detail::require(m_topology.facet_count() == m_baseline.root_count,
            "CPU sparse Page topology/root count mismatch");
        if (m_progress) m_progress(m_context);
        detail::require(!m_deadline.expired(Clock::now()),"CPU sparse Page request deadline");
        check_host_memory(); // Admission precedes the first history-vector allocation.
        const auto status = m_owner.capture_page_history_snapshot(m_owner.current(),m_history);
        if (status == GpuPaintCanonicalStoreShadowStatus::AllocationFailed) throw std::bad_alloc();
        detail::require(status == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared,
            "CPU sparse Page history capture failed");
        check();
        if(memoized_children) {
            static_assert(std::is_nothrow_default_constructible<Memo>::value);
            m_child_memo.reset(MemoAllocator{}.allocate(memo_capacity_entries));
            std::uninitialized_value_construct_n(m_child_memo.get(),memo_capacity_entries);
            check();
        }
        if(encoding_pages) {
            auto origin=find_origin();
            ReaderAllocator allocator;
            auto* memory=allocator.allocate(1u);
            try {std::allocator_traits<ReaderAllocator>::construct(allocator,memory,m_baseline.archive,std::move(origin),
                encoding_pages,[](void* context){static_cast<PageSource*>(context)->step();},this,diagnostics);}
            catch(...){allocator.deallocate(memory,1u);throw;}
            m_granular.reset(memory);check();
        }
    }
    uint32_t facets() const override { return m_baseline.root_count; }
    SourceCacheIdentity cache_identity()const noexcept override {
        // Even an implicit-default baseline without a receipt is bound to its immutable archive.
        return {&m_owner,m_baseline.receipt?static_cast<const void*>(m_baseline.receipt.get()):
            static_cast<const void*>(m_baseline.archive.get()),&m_topology};
    }
    uint32_t group_count() const override { return uint32_t(m_handles.size()); }
    uint64_t token_generation()const noexcept override{return m_token_generation;}
    uint32_t root_token(uint32_t root) override
    {
        Timer timer(m_costs,&Costs::root_calls,&Costs::root_ns);
        step(); detail::require(root < facets(),"CPU sparse Page root range");
        const auto* record = m_baseline.archive->root(root);
        return record ? node_token(record->node,root) : uint32_t(m_baseline.default_state);
    }
    // Also accepts physical node references supplied by another bounded Page
    // reader. Every dereference validates the exact generation and Page kind.
    uint32_t node_token(const GpuPaintArchiveNode& node,uint32_t facet_hint=UINT32_MAX)
    {
        Timer timer(m_costs,&Costs::node_calls,&Costs::node_ns);
        step();
        const auto kind = node[1] & 7u;
        detail::require(gpu_paint_sparse_node_tag_valid(node[1]), "CPU sparse Page descriptor malformed");
        const auto split = gpu_paint_sparse_subdivision(node[1]);
        if (kind == 1u) {
            detail::require(node[0] <= kSurfacePaintMaterialCount && node[2] == UINT32_MAX && node[3] == 0u,
                "CPU sparse Page uniform node malformed");
            return node[0];
        }
        detail::require(kind == 3u && node[0] == 255u && node[2] != UINT32_MAX && node[3] != 0u,
            "CPU sparse Page mixed node malformed");
        // Dense Page ordinals share a small directory block. Generation is part
        // of the directory key, so reused addresses cannot alias old handles.
        const uint64_t directory = uint64_t(node[2] >> 8u) | (uint64_t(split) << 24u) | (uint64_t(node[3]) << 32u);
        auto& index_slot = m_indices[directory].entries[node[2] & 255u];
        if (index_slot != UINT32_MAX) return 0x80000000u | index_slot;
        detail::require(m_handles.size() < 0x7fffffffu,"CPU sparse Page handle range");
        const uint32_t index = uint32_t(m_handles.size());
        m_handles.push_back({node[2],node[3],facet_hint,uint32_t(split)});
        index_slot = index;
        return 0x80000000u | index;
    }
    std::array<uint32_t,4> children(uint32_t group) override
    {
        step(); detail::require(group < m_handles.size(),"CPU sparse Page handle missing");
        if(m_child_memo && group<memo_capacity_entries) {
            const auto& memo=m_child_memo[group];
            if(memo[4]) {++m_memo_hits;return {memo[0],memo[1],memo[2],memo[3]};}
        }
        const auto handle = m_handles[group];
        GpuPaintArchivePage page{};
        ++m_page_reads;
        bool read=false;
        { Timer timer(m_costs,&Costs::page_calls,&Costs::page_ns);
          read=m_granular?m_granular->read_page(handle[0],page,handle[2]):m_reader.read_page(handle[0],page); }
        step();
        detail::require(read && page[17] == handle[1] && (page[18]&7u) == 3u,
            "CPU sparse Page missing payload/generation/kind");
        std::array<uint32_t,4> result{};
        const auto split = static_cast<SurfacePaintSubdivision>(handle[3]);
        detail::require(page[19] == 0u && gpu_paint_archive_padding_valid(page, split),
            "CPU sparse Page padding malformed");
        gpu_paint_compact_pad_row(result.data(), split);
        for (size_t child=0;child<surface_paint_subdivision_child_count(split);++child)
            result[child]=node_token({page[child*4],page[child*4+1],page[child*4+2],page[child*4+3]},handle[2]);
        if(m_child_memo && group<memo_capacity_entries) {
            // Archive and generation handle are immutable for this request.
            auto& memo=m_child_memo[group];
            for(size_t child=0;child<4;++child)memo[child]=result[child];
            memo[4]=1u; ++m_memo_entries; // Publish only after all child tokens succeeded.
        }
        return result;
    }
    Link neighbor(uint32_t root,uint32_t edge) override
    {
        Timer timer(m_costs,&Costs::neighbor_calls,&Costs::neighbor_ns);
        check();
        return page_topology_neighbor(m_topology,root,edge);
    }
    void check() override { check_request(true); }
    void step() override { check_request(false); }
    void geometry_step() override {
        m_geometry_checkpoint.step([&]{if(m_progress)m_progress(m_context);},[&]{check();});
    }
    void reset_tokens() override
    {
        step();++m_token_generation;
        if (m_child_memo) {
            const size_t count=std::min(m_handles.size(),size_t(memo_capacity_entries));
            for(size_t i=0;i<count;++i) {
                if((i&255u)==0u)step();
                m_child_memo[i][4]=0u;
            }
        }
        m_indices.clear();
        m_handles.clear();
    }
    void release_query_storage() override
    {
        reset_tokens();
        // Click has frozen logical keys and will not need the child-token memo
        // or hash buckets while allocating RegionCells. Keep baseline/history,
        // cancellation and memory guards live through final publication checks.
        m_child_memo.reset();
        decltype(m_indices) empty;
        m_indices.swap(empty);
        check();
    }
    uint32_t cache_blocks() const noexcept { return m_reader.cache_blocks(); }
    uint32_t validation_batch() const noexcept { return m_validation_batch; }
    uint32_t encoding_pages() const noexcept {return m_encoding_pages;}
    uint32_t fallback_cache_blocks() const noexcept {return m_granular?m_granular->fallback_blocks():m_reader.cache_blocks();}
    bool canonical_available()const noexcept {return m_granular && m_granular->canonical_available();}
    GranularPageReader::Stats granular_stats()const noexcept {return m_granular?m_granular->stats():GranularPageReader::Stats{};}
    uint64_t source_content_peak_bytes()const noexcept {
        return children_memo_bytes()+(m_granular?m_granular->content_peak_bytes():m_reader.stats().cache_peak_bytes);
    }
    uint64_t configured_source_content_bytes()const noexcept {
        return children_memo_bytes()+(m_encoding_pages?GranularPageReader::max_cache_bytes(m_encoding_pages):m_reader.cache_limit_bytes());
    }
    uint64_t authority_checks() const noexcept { return m_authority_checks; }
    uint64_t children_memo_bytes() const noexcept {return m_child_memo?memo_storage_bytes:0u;}
    uint64_t children_memo_hits() const noexcept {return m_memo_hits;}
    uint64_t children_memo_entries() const noexcept {return m_memo_entries;}
    // Injectable policy observations keep this diagnostic's admission arithmetic
    // reproducible without changing the process-wide production ledger.
    static void admit_host_budget(const SurfacePaintHostMemoryBudget& budget,
        const SurfacePaintHostMemoryStats& stats, uint64_t caller_host_limit_bytes = host_limit_bytes)
    {
        const uint64_t ceiling=std::min(budget.limit_bytes,stats.limit_bytes);
        detail::require(budget.headroom_bytes >= 65536u && stats.used_bytes < ceiling,
            "CPU sparse Page low Host memory or exhausted production cap");
        const uint64_t remaining=std::min(budget.headroom_bytes,ceiling-stats.used_bytes);
        if (auto* scope=surface_paint_host_memory_scope()) {
            scope->limit_bytes=std::min({scope->limit_bytes,caller_host_limit_bytes,scope->used_bytes+
                std::min(remaining,UINT64_MAX-scope->used_bytes)});
        }
    }
    uint64_t page_reads() const noexcept { return m_page_reads; }
    const GpuPaintArchiveReadCursor::Stats& stats() const noexcept { return m_granular?m_granular->fallback_stats():m_reader.stats(); }
private:
    using Clock=std::chrono::steady_clock;
    using Memo=std::array<uint32_t,5>;
    using MemoAllocator=detail::Allocator<Memo>;
    struct MemoDelete {
        void operator()(Memo* memory)const noexcept {
            if(memory){std::destroy_n(memory,memo_capacity_entries);MemoAllocator{}.deallocate(memory,memo_capacity_entries);}
        }
    };
    using ReaderAllocator=SurfacePaintHostAllocator<GranularPageReader,SurfacePaintHostMemoryKind::Directory>;
    struct ReaderDelete {
        void operator()(GranularPageReader* memory)const noexcept {
            if(memory){ReaderAllocator allocator;std::allocator_traits<ReaderAllocator>::destroy(allocator,memory);allocator.deallocate(memory,1u);}
        }
    };
    std::shared_ptr<const GpuPaintWorkingPageArchive> find_origin() {
        const auto& source=m_baseline.archive->canonical_source;
        if(!source || !source->has_compatibility_receipt())return {};
        if(source->matches_archive(*m_baseline.archive))return m_baseline.archive;
        for(const auto& value:m_history.values()) {
            check();
            if(!value)continue;
            const auto candidate=value->page_baseline();
            if(candidate.archive && candidate.archive->canonical_source==source && source->matches_archive(*candidate.archive))
                return candidate.archive;
        }
        return {};
    }
    class Timer {
    public:
        Timer(Costs* costs,uint64_t Costs::*calls,uint64_t Costs::*nanoseconds) noexcept
            : m_costs(costs),m_nanoseconds(nanoseconds) {
            if (m_costs) { ++(m_costs->*calls); if (m_costs->timing) m_started=Clock::now(); }
        }
        ~Timer() noexcept {
            if (m_costs && m_costs->timing) m_costs->*m_nanoseconds+=uint64_t(
                std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-m_started).count());
        }
        Timer(const Timer&)=delete;
        Timer& operator=(const Timer&)=delete;
    private:
        Costs* m_costs;
        uint64_t Costs::*m_nanoseconds;
        Clock::time_point m_started{};
    };
    static uint32_t checked_cache_blocks(uint32_t blocks,bool memo)
    {
        detail::require(blocks==8u || blocks==32u || blocks==48u,"CPU sparse Page unsupported cache slots");
        detail::require(!memo || blocks==32u,"CPU sparse Page children memo requires 32 cache slots");
        detail::require(uint64_t(blocks)*(uint64_t(kGpuPaintArchivePagesPerBlock)*sizeof(GpuPaintArchivePage)+32u)+
            (memo?memo_storage_bytes:0u)<=source_cache_limit_bytes,"CPU sparse Page cache budget");
        return blocks;
    }
    static uint32_t checked_validation_batch(uint32_t batch)
    {
        detail::require(batch==1u || batch==256u,"CPU sparse Page unsupported validation batch");
        return batch;
    }
    void check_request(bool force)
    {
        Timer timer(m_costs,&Costs::check_calls,&Costs::check_ns);
        if (m_progress) m_progress(m_context); // Cancellation remains per operation.
        auto now=Clock::time_point{};
        bool validate=force || ++m_since_authority>=m_validation_batch;
        if(!validate){now=Clock::now();validate=now-m_last_authority_check>=std::chrono::milliseconds(10);}
        if (validate) {
            Timer authority(m_costs,&Costs::authority_calls,&Costs::authority_ns);
            ++m_authority_checks;
            detail::require(m_owner.page_history_snapshot_is_current(m_history),"CPU sparse Page request is stale");
            const auto current=m_owner.current_page_baseline();
            detail::require(current.receipt==m_baseline.receipt && current.archive==m_baseline.archive &&
                current.revision==m_baseline.revision,"CPU sparse Page authority/revision changed");
            now=Clock::now(); // Deadline includes time spent validating a contended owner.
            m_since_authority=0u; m_last_authority_check=now;
        }
        detail::require(!m_deadline.expired(now),"CPU sparse Page request deadline");
        if (now-m_last_pressure_check>=std::chrono::milliseconds(10)) check_host_memory();
    }
    void check_host_memory()
    {
        Timer timer(m_costs,&Costs::memory_calls,&Costs::memory_ns);
        m_last_pressure_check=Clock::now();
        const auto stats=surface_paint_host_memory().stats();
        admit_host_budget(surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),stats.used_bytes),stats,m_host_limit_bytes);
    }
    static GpuPaintCanonicalPageBaseline capture_baseline(GpuPaintCanonicalStoreOwner& owner)
    {
        auto baseline=owner.current_page_baseline();
        detail::require(baseline.valid() && baseline.archive && baseline.root_count > 0u &&
            uint32_t(baseline.default_state) <= kSurfacePaintMaterialCount,"CPU sparse current Page source unavailable");
        return baseline;
    }
    GpuPaintCanonicalStoreOwner& m_owner;
    const SurfacePaintFacetTopology& m_topology;
    const GpuPaintCanonicalPageBaseline m_baseline;
    GpuPaintCanonicalPageHistorySnapshot m_history;
    GpuPaintArchiveReadCursor m_reader;
    PagedVector<std::array<uint32_t,4>> m_handles;
    struct HandleBlock { std::array<uint32_t,256> entries; HandleBlock() noexcept { entries.fill(UINT32_MAX); } };
    std::unordered_map<uint64_t,HandleBlock,std::hash<uint64_t>,std::equal_to<uint64_t>,
        detail::Allocator<std::pair<const uint64_t,HandleBlock>>> m_indices;
    Progress m_progress;
    void* m_context;
    Costs* m_costs;
    const uint32_t m_validation_batch;
    const uint32_t m_encoding_pages;
    uint32_t m_since_authority=0u;
    uint64_t m_authority_checks=0u;
    const Clock::time_point m_started=Clock::now();
    GeometryCheckpoint m_geometry_checkpoint;
    const QueryDeadline m_deadline;
    const uint64_t m_host_limit_bytes;
    Clock::time_point m_last_pressure_check=m_started-std::chrono::milliseconds(10);
    Clock::time_point m_last_authority_check=m_started-std::chrono::milliseconds(10);
    uint64_t m_page_reads=0,m_token_generation=0;
    std::unique_ptr<Memo[],MemoDelete> m_child_memo;
    uint64_t m_memo_hits=0u,m_memo_entries=0u;
    std::unique_ptr<GranularPageReader,ReaderDelete> m_granular;
};
}
