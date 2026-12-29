#pragma once
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <set>
#include <stdexcept>

namespace Slic3r::GUI::PageFill::cpu_sparse {
// Immutable origin metadata allows one-page encoding without expanding the
// enclosing archive block. Unique-visit diagnostics are disabled by the GUI.
class GranularPageReader {
public:
    using Check = void (*)(void*);
    struct Stats {
        uint64_t canonical_requests=0,fallback_requests=0,successful_fills=0;
        uint64_t span_hits=0,span_misses=0,span_refills=0,span_evictions=0;
        uint64_t generated_pages=0,unique_generated_pages=0,unique_requested_pages=0;
        uint64_t unique_spans=0,unique_blocks=0,original_block_revisits=0;
        uint64_t cache_peak_bytes=0,encoding_ns=0,lookup_ns=0,failures=0;
        uint64_t diagnostic_bytes=0,diagnostic_peak_bytes=0;
    };
    GranularPageReader(std::shared_ptr<const GpuPaintWorkingPageArchive> current,
        std::shared_ptr<const GpuPaintWorkingPageArchive> origin,uint32_t width,
        Check check=nullptr,void* context=nullptr,bool diagnostics=true)
        : m_current(std::move(current)),m_origin(std::move(origin)),m_width(checked_width(width)),
          m_fallback(checked_archive(m_current),width==4096u?32u:8u),m_check(check),m_context(context),m_diagnostics(diagnostics),
          m_seen_spans(std::less<uint32_t>{},DiagnosticAllocator<uint32_t>{&m_diagnostic}),
          m_seen_requested(std::less<uint32_t>{},DiagnosticAllocator<uint32_t>{&m_diagnostic}),
          m_seen_blocks(std::less<uint32_t>{},DiagnosticAllocator<uint32_t>{&m_diagnostic})
    {
        checkpoint();
        const auto source=m_current->canonical_source;
        if(source && m_origin && source==m_origin->canonical_source &&
            source->has_compatibility_receipt() && source->matches_archive(*m_origin) &&
            m_current->source_page_capacity==m_origin->source_page_capacity &&
            m_current->source_root_count==m_origin->source_root_count) {
            m_page_count=source->page_count();
            require(source->block_count()==(uint64_t(m_page_count)+4095u)/4096u,
                "canonical block count");
            m_canonical_available=true;
        }
        update_peak();checkpoint();
    }
    static uint64_t max_cache_bytes(uint32_t width)
    {
        checked_width(width);
        return sizeof(GranularPageReader)+32u+
            uint64_t(width==4096u?32u:8u)*(uint64_t(4096u)*sizeof(GpuPaintArchivePage)+32u)+
            (width==4096u?0u:uint64_t(32u)*(uint64_t(width)*sizeof(GpuPaintArchivePage)+32u));
    }
    uint64_t content_peak_bytes() const noexcept
    { return sizeof(GranularPageReader)+32u+m_span_bytes+m_fallback.stats().cache_peak_bytes; }
    Stats stats() const noexcept
    {
        auto result=m_stats;
        result.cache_peak_bytes=m_span_bytes;
        result.diagnostic_bytes=m_diagnostic.bytes;result.diagnostic_peak_bytes=m_diagnostic.peak;
        return result;
    }
    const GpuPaintArchiveReadCursor::Stats& fallback_stats() const noexcept {return m_fallback.stats();}
    uint32_t fallback_blocks() const noexcept {return m_fallback.cache_blocks();}
    uint32_t width() const noexcept {return m_width;}
    bool canonical_available() const noexcept {return m_canonical_available;}
    bool read_page(uint32_t slot,GpuPaintArchivePage& output,uint32_t facet_hint=UINT32_MAX)
    {
        try {
            checkpoint();
            const bool success=read(slot,output,facet_hint);
            if(!success)++m_stats.failures;
            return success;
        } catch(...) {update_peak();++m_stats.failures;throw;}
    }
private:
    using Clock=std::chrono::steady_clock;
    struct Timed {
        uint64_t& total;Clock::time_point began=Clock::now();
        ~Timed() noexcept {total+=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-began).count());}
    };
    struct DiagnosticMemory {uint64_t bytes=0,peak=0;};
    template<class T> struct DiagnosticAllocator {
        using value_type=T;
        template<class U> struct rebind {using other=DiagnosticAllocator<U>;};
        DiagnosticMemory* memory=nullptr;
        DiagnosticAllocator() noexcept=default;
        explicit DiagnosticAllocator(DiagnosticMemory* value) noexcept:memory(value){}
        template<class U> DiagnosticAllocator(const DiagnosticAllocator<U>& other) noexcept:memory(other.memory){}
        T* allocate(size_t n) {
            T* result=SurfacePaintHostAllocator<T,SurfacePaintHostMemoryKind::Scratch>{}.allocate(n);
            memory->bytes+=uint64_t(n)*sizeof(T)+32u;memory->peak=std::max(memory->peak,memory->bytes);
            return result;
        }
        void deallocate(T* pointer,size_t n) noexcept {
            memory->bytes-=uint64_t(n)*sizeof(T)+32u;
            SurfacePaintHostAllocator<T,SurfacePaintHostMemoryKind::Scratch>{}.deallocate(pointer,n);
        }
        template<class U> bool operator==(const DiagnosticAllocator<U>& other) const noexcept {return memory==other.memory;}
        template<class U> bool operator!=(const DiagnosticAllocator<U>& other) const noexcept {return !(*this==other);}
    };
    using Seen=std::set<uint32_t,std::less<uint32_t>,DiagnosticAllocator<uint32_t>>;
    struct Span {
        uint32_t first=UINT32_MAX;uint64_t used=0;
        GpuPaintWorkingPageArchive::Block pages;
    };
    static void require(bool value,const char* reason) {if(!value)throw std::runtime_error(reason);}
    static uint32_t checked_width(uint32_t width)
    {require(width==4096u || width==64u || width==1u,"unsupported canonical encoding width");return width;}
    static const GpuPaintWorkingPageArchive& checked_archive(const std::shared_ptr<const GpuPaintWorkingPageArchive>& value)
    {require(bool(value),"missing current page archive");return *value;}
    void checkpoint() {m_steps=0;if(m_check)m_check(m_context);}
    void step() {if(++m_steps>=32u)checkpoint();}
    void update_peak() noexcept {m_stats.cache_peak_bytes=m_span_bytes;}
    void record_fill(uint32_t first,uint32_t count)
    {
        if(!m_diagnostics)return;
        const uint32_t span=first/m_width,block=first/4096u;
        const auto inserted=m_seen_spans.insert(span);
        bool new_block=false;
        try {new_block=m_seen_blocks.insert(block).second;}
        catch(...) {if(inserted.second)m_seen_spans.erase(inserted.first);throw;}
        ++m_stats.successful_fills;m_stats.generated_pages+=count;
        if(inserted.second)m_stats.unique_generated_pages+=count;else ++m_stats.span_refills;
        if(!new_block)++m_stats.original_block_revisits;
        m_stats.unique_spans=m_seen_spans.size();m_stats.unique_blocks=m_seen_blocks.size();
    }
    void record_request(uint32_t page)
    {if(m_diagnostics){m_seen_requested.insert(page);m_stats.unique_requested_pages=m_seen_requested.size();}}
    bool read(uint32_t slot,GpuPaintArchivePage& output,uint32_t facet_hint)
    {
        if(slot<m_current->source_page_capacity)return false;
        (void)facet_hint;
        const uint32_t page=slot-m_current->source_page_capacity,block=page/4096u;
        const bool canonical=m_canonical_available && m_current->canonical_source==m_origin->canonical_source &&
            m_current->source_page_capacity==m_origin->source_page_capacity &&
            m_current->source_root_count==m_origin->source_root_count && m_current->has_block(block) &&
            !m_current->blocks[block] &&
            !(block<m_current->cold_blocks.size() && m_current->cold_blocks[block]) &&
            block<m_current->canonical_source->block_count() &&
            block<m_current->canonical_live_blocks.size() && m_current->canonical_live_blocks[block]!=0u;
        if(!canonical) {
            ++m_stats.fallback_requests;GpuPaintArchivePage result{};
            const bool success=m_fallback.read_page(slot,result);update_peak();checkpoint();
            if(success)output=result;return success;
        }
        ++m_stats.canonical_requests;
        if(page>=m_page_count)return false;
        if(m_width==4096u) {
            const auto before=m_fallback.stats();GpuPaintArchivePage result{};
            const bool success=m_fallback.read_page(slot,result);
            const auto& after=m_fallback.stats();
            m_stats.encoding_ns+=(after.encode_us-before.encode_us)*1000u;
            if(after.encoded_blocks>before.encoded_blocks) {
                ++m_stats.span_misses;
                record_fill(block*4096u,std::min(4096u,m_page_count-block*4096u));
                m_stats.span_evictions+=after.cache_evictions-before.cache_evictions;
            } else if(success)++m_stats.span_hits;
            update_peak();checkpoint();
            if(success) {record_request(page);output=result;}return success;
        }
        const uint32_t first=(page/m_width)*m_width;
        for(auto& span:m_spans) {
            step();if(span.first==first) {
                require(page-first<span.pages.size(),"canonical cached span range");
                checkpoint();record_request(page);span.used=++m_clock;++m_stats.span_hits;
                output=span.pages[page-first];return true;
            }
        }
        ++m_stats.span_misses;
        auto* oldest=&m_spans[0];
        for(auto& span:m_spans) {step();if(span.used<oldest->used)oldest=&span;}
        checkpoint();
        const auto capacity=oldest->pages.capacity();oldest->pages.reserve(m_width);
        if(oldest->pages.capacity()!=capacity)
            m_span_bytes+=(oldest->pages.capacity()-capacity)*sizeof(GpuPaintArchivePage)+(capacity==0u?32u:0u);
        update_peak();
        if(oldest->first!=UINT32_MAX)++m_stats.span_evictions;
        oldest->first=UINT32_MAX;oldest->used=0u;
        const uint32_t count=std::min(m_width,m_page_count-first);
        oldest->pages.resize(count);
        {
            Timed timing{m_stats.encoding_ns};
            // Keep cancellation and authority checks bounded even on the 64-page span.
            for (uint32_t offset=0; offset<count; ++offset) {
                checkpoint();
                m_current->canonical_source->encode_pages(first+offset, 1u, &oldest->pages[offset], &m_stats.lookup_ns);
            }
        }
        checkpoint();record_fill(first,count);
        oldest->first=first;oldest->used=++m_clock;
        record_request(page);output=oldest->pages[page-first];return true;
    }
    std::shared_ptr<const GpuPaintWorkingPageArchive> m_current,m_origin;
    uint32_t m_width;
    GpuPaintArchiveReadCursor m_fallback;
    Check m_check=nullptr;void* m_context=nullptr;
    bool m_diagnostics=true;
    uint32_t m_page_count=0,m_steps=0;bool m_canonical_available=false;
    uint64_t m_clock=0,m_span_bytes=0;
    std::array<Span,32u> m_spans;
    Stats m_stats;
    DiagnosticMemory m_diagnostic;
    Seen m_seen_spans,m_seen_requested,m_seen_blocks;
};
} // namespace Slic3r::GUI::PageFill::cpu_sparse
