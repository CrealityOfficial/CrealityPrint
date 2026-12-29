#ifndef slic3r_GUI_GpuPaintHistoryFacetIndex_hpp_
#define slic3r_GUI_GpuPaintHistoryFacetIndex_hpp_

#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <array>
#include <cassert>
#include <memory>
#include <utility>
#include <vector>

namespace Slic3r::GUI {

// CPU execution indices only. The shader still uses its dense facet-head ABI.
class GpuPaintHistoryFacetIndex {
public:
    static constexpr size_t page_size = 1024u;
    GpuPaintHistoryFacetIndex() = default;
    GpuPaintHistoryFacetIndex(const GpuPaintHistoryFacetIndex&) = delete;
    GpuPaintHistoryFacetIndex& operator=(const GpuPaintHistoryFacetIndex&) = delete;
    GpuPaintHistoryFacetIndex(GpuPaintHistoryFacetIndex&& other) noexcept
        : m_pages(std::move(other.m_pages)), m_size(std::exchange(other.m_size, 0u)),
          m_allocated_pages(std::exchange(other.m_allocated_pages, 0u)), m_default(other.m_default) {}
    GpuPaintHistoryFacetIndex& operator=(GpuPaintHistoryFacetIndex&& other) noexcept {
        if (this != &other) {
            m_pages = std::move(other.m_pages);
            m_size = std::exchange(other.m_size, 0u);
            m_allocated_pages = std::exchange(other.m_allocated_pages, 0u);
            m_default = other.m_default;
        }
        return *this;
    }

    void assign(size_t count, uint32_t value) {
        Pages pages(count == 0u ? 0u : (count - 1u) / page_size + 1u);
        m_pages.swap(pages);
        m_size = count;
        m_default = value;
        m_allocated_pages = 0u;
    }

    void clear() noexcept {
        m_pages.clear();
        m_size = 0u;
        m_allocated_pages = 0u;
    }

    size_t size() const noexcept { return m_size; }
    bool empty() const noexcept { return m_size == 0u; }
    uint64_t allocated_bytes() const noexcept {
        return uint64_t(m_pages.capacity()) * sizeof(PagePtr) +
            (m_pages.capacity() != 0u ? 32u : 0u) +
            uint64_t(m_allocated_pages) * (sizeof(Page) + 32u);
    }

    void prepare(size_t facet) {
        assert(facet < m_size);
        auto& page = m_pages[facet / page_size];
        if (!page) {
            PageAllocator allocator;
            Page* storage = allocator.allocate(1u);
            std::allocator_traits<PageAllocator>::construct(allocator, storage, m_default);
            page.reset(storage);
            ++m_allocated_pages;
        }
    }

    uint32_t& operator[](size_t facet) {
        prepare(facet);
        return m_pages[facet / page_size]->values[facet % page_size];
    }

    uint32_t operator[](size_t facet) const noexcept {
        assert(facet < m_size);
        const auto& page = m_pages[facet / page_size];
        return page ? page->values[facet % page_size] : m_default;
    }

    bool equals_dense(const std::vector<uint32_t>& values) const noexcept {
        if (values.size() != m_size) return false;
        for (size_t facet = 0u; facet < m_size; ++facet)
            if ((*this)[facet] != values[facet]) return false;
        return true;
    }

private:
    struct Page {
        explicit Page(uint32_t value) noexcept { values.fill(value); }
        std::array<uint32_t, page_size> values;
    };
    using PageAllocator = SurfacePaintHostAllocator<Page, SurfacePaintHostMemoryKind::Scratch>;
    struct PageDeleter {
        void operator()(Page* page) const noexcept {
            PageAllocator allocator;
            std::allocator_traits<PageAllocator>::destroy(allocator, page);
            allocator.deallocate(page, 1u);
        }
    };
    using PagePtr = std::unique_ptr<Page, PageDeleter>;
    using Pages = SurfacePaintHostVector<PagePtr>;
    Pages m_pages;
    size_t m_size = 0u;
    size_t m_allocated_pages = 0u;
    uint32_t m_default = UINT32_MAX;
};

inline void gpu_paint_assign_history_facet_indices(
    GpuPaintHistoryFacetIndex& heads, GpuPaintHistoryFacetIndex& tails,
    size_t count, uint32_t value)
{
    GpuPaintHistoryFacetIndex new_heads, new_tails;
    new_heads.assign(count, value);
    new_tails.assign(count, value);
    heads = std::move(new_heads);
    tails = std::move(new_tails);
}

} // namespace Slic3r::GUI
#endif
