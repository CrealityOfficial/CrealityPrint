#ifndef slic3r_SurfacePaintNodeBlocks_hpp_
#define slic3r_SurfacePaintNodeBlocks_hpp_

#include "SurfacePaintHostMemory.hpp"
#include <algorithm>
#include <cassert>
#include <initializer_list>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace Slic3r {

// Logical nodes in bounded contiguous blocks. No tree links or GPU addresses.
// Const iteration is deliberately the only iterator API: reading a non-const
// snapshot must never trigger COW. Edits use append/assign/sort explicitly.
// Copies share a directory; subranges own ONLY intersecting blocks, so a small
// Undo replacement cannot accidentally retain every block of an old version.
template<class T>
class SurfacePaintNodeBlocks {
    static constexpr size_t block_size = 4096;
    using Block = SurfacePaintHostVector<T, SurfacePaintHostMemoryKind::Nodes>;
    struct Span { std::shared_ptr<Block> block; size_t offset, count, end; };
    using Directory = SurfacePaintHostVector<Span, SurfacePaintHostMemoryKind::Directory>;
    std::shared_ptr<Directory> m_spans;

    template<class V, class... Args> static std::shared_ptr<V> make_directory_value(Args&&... args) {
        return std::allocate_shared<V>(SurfacePaintHostAllocator<V, SurfacePaintHostMemoryKind::Directory>{},
                                      std::forward<Args>(args)...);
    }
    void writable_directory() {
        if (!m_spans) m_spans = make_directory_value<Directory>();
        else if (!m_spans.unique()) m_spans = make_directory_value<Directory>(*m_spans);
    }
    size_t span_index(size_t index) const {
        assert(index < size());
        return size_t(std::upper_bound(m_spans->begin(), m_spans->end(), index,
            [](size_t value, const Span& span) { return value < span.end; }) - m_spans->begin());
    }
    const T& in_span(size_t index, size_t span_index_value) const {
        const Span& span = (*m_spans)[span_index_value];
        return (*span.block)[span.offset + index - (span.end - span.count)];
    }
    void append_span(const Span& source, size_t offset, size_t count) {
        if (count == 0) return;
        writable_directory();
        const size_t old_size = size();
        if (count > std::numeric_limits<size_t>::max() - old_size) throw std::length_error("paint nodes");
        if (!m_spans->empty()) {
            Span& tail = m_spans->back();
            if (tail.block == source.block && tail.offset + tail.count == offset) {
                tail.count += count; tail.end += count; return;
            }
        }
        m_spans->push_back({source.block, offset, count, old_size + count});
    }
public:
    using value_type = T;
    class const_iterator {
        friend class SurfacePaintNodeBlocks;
        const SurfacePaintNodeBlocks* m_owner = nullptr;
        size_t m_index = 0;
        mutable size_t m_span = 0;
        const_iterator(const SurfacePaintNodeBlocks* owner, size_t index) : m_owner(owner), m_index(index) {}
    public:
        using iterator_category = std::random_access_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = const T*;
        using reference = const T&;
        const_iterator() = default;
        reference operator*() const {
            assert(m_owner && m_index < m_owner->size());
            const auto& spans = *m_owner->m_spans;
            if (m_span >= spans.size() || m_index >= spans[m_span].end ||
                m_index < spans[m_span].end - spans[m_span].count) {
                if (m_span + 1 < spans.size() && m_index == spans[m_span].end) ++m_span;
                else m_span = m_owner->span_index(m_index);
            }
            return m_owner->in_span(m_index, m_span);
        }
        pointer operator->() const { return &**this; }
        reference operator[](difference_type n) const { return *(*this + n); }
        const_iterator& operator++() { ++m_index; return *this; }
        const_iterator operator++(int) { auto old = *this; ++*this; return old; }
        const_iterator& operator--() { --m_index; return *this; }
        const_iterator operator--(int) { auto old = *this; --*this; return old; }
        const_iterator& operator+=(difference_type n) { m_index = size_t(difference_type(m_index) + n); return *this; }
        const_iterator& operator-=(difference_type n) { return *this += -n; }
        friend const_iterator operator+(const_iterator it, difference_type n) { return it += n; }
        friend const_iterator operator+(difference_type n, const_iterator it) { return it += n; }
        friend const_iterator operator-(const_iterator it, difference_type n) { return it -= n; }
        friend difference_type operator-(const_iterator a, const_iterator b) {
            assert(a.m_owner == b.m_owner); return difference_type(a.m_index) - difference_type(b.m_index);
        }
        friend bool operator==(const_iterator a, const_iterator b) { return a.m_owner == b.m_owner && a.m_index == b.m_index; }
        friend bool operator!=(const_iterator a, const_iterator b) { return !(a == b); }
        friend bool operator<(const_iterator a, const_iterator b) { return a - b < 0; }
        friend bool operator>(const_iterator a, const_iterator b) { return b < a; }
        friend bool operator<=(const_iterator a, const_iterator b) { return !(b < a); }
        friend bool operator>=(const_iterator a, const_iterator b) { return !(a < b); }
    };
    SurfacePaintNodeBlocks() = default;
    SurfacePaintNodeBlocks(std::initializer_list<T> values) { assign(values.begin(), values.end()); }
    SurfacePaintNodeBlocks(const_iterator first, const_iterator last) { insert(end(), first, last); }
    size_t size() const noexcept { return m_spans && !m_spans->empty() ? m_spans->back().end : 0; }
    bool empty() const noexcept { return size() == 0; }
    size_t block_spans() const noexcept { return m_spans ? m_spans->size() : 0; }
    const T& operator[](size_t index) const { return in_span(index, span_index(index)); }
    const T& front() const { return (*this)[0]; }
    const T& back() const { return (*this)[size() - 1]; }
    const_iterator begin() const { return {this, 0}; }
    const_iterator end() const { return {this, size()}; }
    const_iterator cbegin() const { return begin(); }
    const_iterator cend() const { return end(); }
    void clear() noexcept { m_spans.reset(); }
    void swap(SurfacePaintNodeBlocks& other) noexcept { m_spans.swap(other.m_spans); }
    // A count hint must not preallocate the cumulative payload at checkpoints.
    void reserve(size_t) noexcept {}
    void push_back(const T& value) {
        // value may refer into our own tail; retain it through vector growth.
        const T copy = value;
        writable_directory();
        if (!m_spans->empty()) {
            Span& tail = m_spans->back();
            if (tail.block.unique() && tail.offset == 0 && tail.count == tail.block->size() && tail.count < block_size) {
                if (tail.block->size() == tail.block->capacity())
                    tail.block->reserve(std::min(block_size, std::max(size_t(16), tail.count * 2)));
                tail.block->push_back(copy); ++tail.count; ++tail.end; return;
            }
        }
        auto block = make_directory_value<Block>();
        block->reserve(16); block->push_back(copy);
        const size_t next_end = size() + 1;
        m_spans->push_back({std::move(block), 0, 1, next_end});
    }
    template<class... Args> void emplace_back(Args&&... args) { push_back(T{std::forward<Args>(args)...}); }
    // Shared range append is the checkpoint -> Store -> history handoff.
    void insert(const_iterator position, const_iterator first, const_iterator last) {
        if (position != end() || first.m_owner != last.m_owner || last < first)
            throw std::invalid_argument("paint node range append");
        if (first == last) return;
        const SurfacePaintNodeBlocks source = *first.m_owner; // also makes self-append safe
        size_t index = first.m_index;
        for (size_t s = source.span_index(index); index < last.m_index; ++s) {
            const Span& span = (*source.m_spans)[s];
            const size_t count = std::min(last.m_index, span.end) - index;
            append_span(span, span.offset + index - (span.end - span.count), count);
            index += count;
        }
    }
    template<class Iterator> void assign(Iterator first, Iterator last) {
        SurfacePaintNodeBlocks next;
        for (; first != last; ++first) next.push_back(*first);
        swap(next);
    }
    void assign(const_iterator first, const_iterator last) { SurfacePaintNodeBlocks next(first, last); swap(next); }
    template<class Compare> void sort(Compare compare) {
        // Unordered image import only. Sort private blocks and merge with one
        // cursor per block; never allocate a model-sized flat scratch vector.
        // Like std::sort, a failed operation may leave this private value
        // partially sorted. Previously shared versions remain untouched.
        if (empty()) return;
        writable_directory();
        for (Span& span : *m_spans) {
            if (!span.block.unique() || span.offset != 0 || span.count != span.block->size()) {
                auto block = make_directory_value<Block>(span.block->begin() + span.offset,
                                                         span.block->begin() + span.offset + span.count);
                span.block = std::move(block); span.offset = 0;
            }
            std::sort(span.block->begin(), span.block->end(), compare);
        }
        if (m_spans->size() == 1) return;
        struct Cursor { size_t span, index; };
        const auto later = [&](const Cursor& left, const Cursor& right) {
            return compare((*(*m_spans)[right.span].block)[right.index],
                           (*(*m_spans)[left.span].block)[left.index]);
        };
        SurfacePaintHostVector<Cursor> heap;
        heap.reserve(m_spans->size());
        for (size_t i = 0; i < m_spans->size(); ++i) heap.push_back({i, 0});
        std::make_heap(heap.begin(), heap.end(), later);
        SurfacePaintNodeBlocks sorted;
        while (!heap.empty()) {
            std::pop_heap(heap.begin(), heap.end(), later);
            Cursor cursor = heap.back(); heap.pop_back();
            const Block& block = *(*m_spans)[cursor.span].block;
            sorted.push_back(block[cursor.index]);
            if (++cursor.index < block.size()) {
                heap.push_back(cursor);
                std::push_heap(heap.begin(), heap.end(), later);
            }
        }
        swap(sorted);
    }
    // Exact immutable storage proof for two arbitrary ranges. Comparing each
    // intersecting span (not just endpoints or hashes) proves that untouched
    // gaps in a bulk root transaction are byte-for-byte the same payload.
    bool range_shares_sequence_with(
        const_iterator first, const_iterator last,
        const_iterator other_first, const_iterator other_last) const {
        if (first.m_owner != this || last.m_owner != this || last < first ||
            other_first.m_owner != other_last.m_owner ||
            other_last < other_first ||
            size_t(last - first) != size_t(other_last - other_first))
            return false;
        if (first == last) return true;
        const auto& other = *other_first.m_owner;
        size_t left_span = span_index(first.m_index);
        size_t right_span = other.span_index(other_first.m_index);
        size_t left_index = first.m_index;
        size_t right_index = other_first.m_index;
        while (left_index < last.m_index) {
            const Span& left = (*m_spans)[left_span];
            const Span& right = (*other.m_spans)[right_span];
            const size_t left_offset = left.offset + left_index -
                (left.end - left.count);
            const size_t right_offset = right.offset + right_index -
                (right.end - right.count);
            if (left.block != right.block || left_offset != right_offset)
                return false;
            const size_t count = std::min(
                std::min(left.end, last.m_index) - left_index,
                std::min(right.end, other_last.m_index) - right_index);
            left_index += count;
            right_index += count;
            if (left_index == left.end) ++left_span;
            if (right_index == right.end) ++right_span;
        }
        return true;
    }
    // Exact immutable storage proof for a complete sequence versus a range.
    bool shares_sequence_with(const_iterator first, const_iterator last) const {
        return range_shares_sequence_with(begin(), end(), first, last);
    }
    bool operator==(const SurfacePaintNodeBlocks& other) const {
        return m_spans == other.m_spans || (size() == other.size() && std::equal(begin(), end(), other.begin()));
    }
    bool operator!=(const SurfacePaintNodeBlocks& other) const { return !(*this == other); }
};
}
#endif
