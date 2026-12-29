#pragma once
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <algorithm>
#include <array>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace Slic3r::GUI::PageFill::cpu_sparse {

// Members, handles and summaries grow by fixed blocks, never by copying their
// entire payload. A read-only view shares just this payload, not a query lease.
template<class T, size_t BlockSize = 1024u> class PagedVector {
    static_assert(std::is_trivially_copyable<T>::value && std::is_nothrow_default_constructible<T>::value &&
        std::is_trivially_destructible<T>::value && BlockSize != 0u);
    using Allocator = SurfacePaintHostAllocator<T, SurfacePaintHostMemoryKind::Scratch>;
    using DirectoryAllocator = SurfacePaintHostAllocator<T*, SurfacePaintHostMemoryKind::Scratch>;
    struct IndependentScope {
        SurfacePaintHostMemoryScope* previous = surface_paint_host_memory_scope();
        IndependentScope() { surface_paint_host_memory_scope() = nullptr; }
        ~IndependentScope() { surface_paint_host_memory_scope() = previous; }
    };
    struct Storage {
        T** blocks = nullptr;
        size_t block_count = 0u, block_capacity = 0u;
        size_t size = 0;
        static constexpr uint64_t control_bytes = 256u;
        uint64_t bytes() const noexcept {
            return control_bytes + block_count * (sizeof(T) * BlockSize + 32u) +
                (block_capacity ? block_capacity * sizeof(T*) + 32u : 0u);
        }
        ~Storage() {
            // The mutable owner retires its private admission separately. The
            // last read-only owner may be on another thread or private scope.
            IndependentScope independent;
            for (size_t i=0u;i<block_count;++i) Allocator{}.deallocate(blocks[i], BlockSize);
            if(blocks)DirectoryAllocator{}.deallocate(blocks,block_capacity);
            surface_paint_host_memory().release(control_bytes, SurfacePaintHostMemoryKind::Scratch);
        }
        T& at(size_t i) const { return blocks[i / BlockSize][i % BlockSize]; }
    };
public:
    template<bool Const> class Iterator {
        using Owner = std::conditional_t<Const, const Storage, Storage>;
        Owner* owner = nullptr;
        size_t index = 0;
        friend class PagedVector;
        template<bool> friend class Iterator;
    public:
        using iterator_category = std::random_access_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using reference = std::conditional_t<Const, const T&, T&>;
        using pointer = std::conditional_t<Const, const T*, T*>;
        Iterator() = default;
        Iterator(Owner* p, size_t i) : owner(p), index(i) {}
        template<bool C = Const, std::enable_if_t<C, int> = 0>
        Iterator(const Iterator<false>& other) : owner(other.owner), index(other.index) {}
        reference operator*() const { return owner->at(index); }
        pointer operator->() const { return &owner->at(index); }
        reference operator[](difference_type n) const { return *(*this + n); }
        Iterator& operator++() { ++index; return *this; }
        Iterator operator++(int) { auto old = *this; ++*this; return old; }
        Iterator& operator--() { --index; return *this; }
        Iterator operator--(int) { auto old = *this; --*this; return old; }
        Iterator& operator+=(difference_type n) { index = size_t(difference_type(index) + n); return *this; }
        Iterator& operator-=(difference_type n) { return *this += -n; }
        friend Iterator operator+(Iterator i, difference_type n) { i += n; return i; }
        friend Iterator operator+(difference_type n, Iterator i) { i += n; return i; }
        friend Iterator operator-(Iterator i, difference_type n) { i -= n; return i; }
        friend difference_type operator-(Iterator a, Iterator b) { return difference_type(a.index) - difference_type(b.index); }
        friend bool operator==(Iterator a, Iterator b) { return a.owner == b.owner && a.index == b.index; }
        friend bool operator!=(Iterator a, Iterator b) { return !(a == b); }
        friend bool operator<(Iterator a, Iterator b) { return a.index < b.index; }
        friend bool operator>(Iterator a, Iterator b) { return b < a; }
        friend bool operator<=(Iterator a, Iterator b) { return !(b < a); }
        friend bool operator>=(Iterator a, Iterator b) { return !(a < b); }
    };
    using value_type = T;
    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;
    class View {
        friend class PagedVector;
        std::shared_ptr<const Storage> owner;
        explicit View(std::shared_ptr<const Storage> value) : owner(std::move(value)) {}
    public:
        View() = default;
        size_t size() const noexcept { return owner ? owner->size : 0u; }
        bool empty() const noexcept { return size() == 0u; }
        View share() const { return *this; }
        uint64_t retained_bytes() const noexcept { return owner ? owner->bytes() : 0u; }
        const T& operator[](size_t i) const { return owner->at(i); }
        const_iterator begin() const { return {owner.get(), 0u}; }
        const_iterator end() const { return {owner.get(), size()}; }
        template<class Range> bool operator==(const Range& other) const { return size() == other.size() && std::equal(begin(), end(), other.begin()); }
        template<class Function> void for_each_block(Function&& function) const {
            for (size_t i = 0; i < size(); i += BlockSize)
                function(&(*this)[i], std::min(BlockSize, size() - i));
        }
    };
    PagedVector() = default;
    PagedVector(std::initializer_list<T> items) { PagedVector value; for (const auto& item : items) value.push_back(item); swap(value); }
    PagedVector(const PagedVector& other) { PagedVector value; for (const auto& item : other) value.push_back(item); swap(value); }
    PagedVector& operator=(const PagedVector& other) { if (this != &other) { PagedVector copy(other); swap(copy); } return *this; }
    PagedVector(PagedVector&& other) noexcept { swap(other); }
    PagedVector& operator=(PagedVector&& other) noexcept { if (this != &other) { clear(); swap(other); } return *this; }
    ~PagedVector() { clear(); }
    size_t size() const noexcept { return m_owner ? m_owner->size : 0u; }
    bool empty() const noexcept { return size() == 0u; }
    size_t capacity() const noexcept { return m_owner ? m_owner->block_count * BlockSize : 0u; }
    uint64_t retained_bytes() const noexcept { return m_owner ? m_owner->bytes() : 0u; }
    const T& operator[](size_t i) const { return m_owner->at(i); }
    T& operator[](size_t i) { writable(); return m_owner->at(i); }
    const T& front() const { return (*this)[0u]; }
    T& front() { return (*this)[0u]; }
    const T& back() const { return (*this)[size() - 1u]; }
    T& back() { return (*this)[size() - 1u]; }
    const_iterator begin() const { return {m_owner.get(), 0u}; }
    const_iterator end() const { return {m_owner.get(), size()}; }
    const_iterator cbegin() const { return begin(); }
    const_iterator cend() const { return end(); }
    iterator begin() { writable(); return {m_owner.get(), 0u}; }
    iterator end() { writable(); return {m_owner.get(), size()}; }
    void reserve(size_t count) {
        writable();
        if (!count) return;
        if (!m_owner) {
            static_assert(sizeof(Storage) + 64u <= Storage::control_bytes);
            auto& memory = surface_paint_host_memory();
            memory.acquire(Storage::control_bytes, SurfacePaintHostMemoryKind::Scratch);
            try { m_owner = std::make_shared<Storage>(); }
            catch (...) { memory.release(Storage::control_bytes, SurfacePaintHostMemoryKind::Scratch); throw; }
            m_scope = surface_paint_host_memory_scope();
        }
        while (capacity() < count) {
            // Reserve the small directory before allocating the payload, so a
            // failing allocation cannot orphan a block or its ledger charge.
            if (m_owner->block_count == m_owner->block_capacity) {
                const size_t count=std::max(size_t(8u),m_owner->block_capacity*2u);
                auto** directory=DirectoryAllocator{}.allocate(count);
                if(m_owner->blocks) {
                    std::copy_n(m_owner->blocks,m_owner->block_count,directory);
                    DirectoryAllocator{}.deallocate(m_owner->blocks,m_owner->block_capacity);
                }
                m_owner->blocks=directory;m_owner->block_capacity=count;
            }
            auto* block = Allocator{}.allocate(BlockSize);
            std::uninitialized_value_construct_n(block, BlockSize);
            m_owner->blocks[m_owner->block_count++]=block;
        }
    }
    void push_back(const T& item) { reserve(size() + 1u); m_owner->at(m_owner->size++) = item; }
    void resize(size_t count) { reserve(count); if (m_owner) { for (size_t i = size(); i < count; ++i) m_owner->at(i) = T{}; m_owner->size = count; } }
    template<class Input> void insert(iterator position, Input first, Input last) {
        if (position != end()) throw std::logic_error("Page members only support append");
        for (; first != last; ++first) push_back(*first);
    }
    iterator erase(iterator first, iterator last) {
        writable(); const size_t offset = size_t(first - begin());
        const size_t count = size_t(last - first);
        std::move(last, end(), first); if (m_owner) m_owner->size -= count;
        return {m_owner.get(), offset};
    }
    void clear() noexcept {
        if (m_owner && m_scope && surface_paint_host_memory_scope() == m_scope)
            m_scope->released(m_owner->bytes());
        m_owner.reset(); m_scope = nullptr;
    }
    void swap(PagedVector& other) noexcept { m_owner.swap(other.m_owner); std::swap(m_scope, other.m_scope); }
    View share() const { return View(m_owner); }
    template<class Function> void for_each_block(Function&& function) const { share().for_each_block(std::forward<Function>(function)); }
    template<class Range> bool operator==(const Range& other) const { return size() == other.size() && std::equal(begin(), end(), other.begin()); }
    template<class Range> bool operator!=(const Range& other) const { return !(*this == other); }
private:
    void writable() const {
        if (m_owner && m_owner.use_count() != 1) throw std::logic_error("shared Page members are immutable");
        if (m_owner && m_scope != surface_paint_host_memory_scope())
            throw std::logic_error("Page member mutation requires its original allocation scope");
    }
    std::shared_ptr<Storage> m_owner;
    SurfacePaintHostMemoryScope* m_scope = nullptr;
};
}
