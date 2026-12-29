#include "WorkingPageArchive.hpp"
#include "CanonicalPageSource.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTypes.hpp"

#include <algorithm>
#include <array>
#include <exception>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <future>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <sys/types.h>
#endif

namespace Slic3r::GUI {
namespace {
constexpr uint32_t invalid = std::numeric_limits<uint32_t>::max();
constexpr uint64_t cold_disk_quota = uint64_t(8u) << 30u;
std::atomic<uint64_t>& cold_disk_reserved()
{
    static std::atomic<uint64_t> bytes{0u};
    return bytes;
}
uint64_t cold_block_checksum(const GpuPaintWorkingPageArchive::Block& block)
{
    uint64_t hash = 14695981039346656037ull;
    const auto* data = reinterpret_cast<const unsigned char*>(block.data());
    for (size_t i = 0u; i < block.size() * sizeof(GpuPaintArchivePage); ++i)
        hash = (hash ^ data[i]) * 1099511628211ull;
    return hash;
}
bool mixed(const GpuPaintArchiveNode& n) { return (n[1] & 7u) == 3u; }
void require(bool condition) { if (!condition) throw std::runtime_error("invalid archived paint page"); }
void append_empty_page(GpuPaintWorkingPageArchive::Block& block)
{
    require(block.size() < kGpuPaintArchivePagesPerBlock);
    // Cap geometric growth at the physical block size; keep small tails small.
    if (block.size() == block.capacity())
        block.reserve(std::min<size_t>(kGpuPaintArchivePagesPerBlock,
            std::max<size_t>(1u, block.capacity() * 2u)));
    block.push_back({});
}
// Workers write independent slots. COW root metadata, semantic trees and
// reference counts are merged by the caller after all workers have joined.
template<class Function>
void archive_parallel_ranges(size_t count, uint32_t workers, Function&& function)
{
    workers = std::max(1u, std::min<uint32_t>(workers,
        static_cast<uint32_t>(std::min<size_t>(count, UINT32_MAX))));
    std::vector<std::future<void>> jobs;
    jobs.reserve(workers - 1u);
    for (uint32_t i = 1u; i < workers; ++i)
        jobs.emplace_back(std::async(std::launch::async, [&, i] {
            function(count * i / workers, count * (i + 1u) / workers);
        }));
    // Async future destruction also joins when a partition throws.
    function(0u, count / workers);
    for (auto& job : jobs) job.get();
}
template<class T, class... Args>
std::shared_ptr<T> archive_shared(Args&&... args)
{
    return std::allocate_shared<T>(
        SurfacePaintHostAllocator<T, SurfacePaintHostMemoryKind::Archive>{},
        std::forward<Args>(args)...);
}
GpuPaintArchiveNode child(const GpuPaintArchivePage& p, uint32_t c)
{
    return {p[c * 4], p[c * 4 + 1], p[c * 4 + 2], p[c * 4 + 3]};
}
void validate_node(const GpuPaintArchiveNode& n)
{
    require(gpu_paint_sparse_node_tag_valid(n[1]));
    require(mixed(n) ? n[0] == 255u && n[2] != invalid && n[3] != 0u :
        (n[1] & 7u) == 1u && surface_paint_hierarchy_state_code_is_valid(n[0]) && n[2] == invalid && n[3] == 0u);
}
bool archive_same_payload_at(const GpuPaintWorkingPageArchive& a,
    const GpuPaintWorkingPageArchive& b, uint32_t block)
{
    if (block >= a.blocks.size() || block >= b.blocks.size()) return false;
    if (a.blocks[block]) return a.blocks[block] == b.blocks[block];
    return !b.blocks[block] && block < a.cold_blocks.size() &&
        block < b.cold_blocks.size() && a.cold_blocks[block] &&
        a.cold_blocks[block] == b.cold_blocks[block];
}
GpuPaintArchiveReadReport archive_read_report(const GpuPaintArchiveReadCursor& reader) noexcept
{
    const auto& s = reader.stats();
    GpuPaintArchiveReadReport out;
    out.readers = 1u;
    out.cache_limit_bytes = reader.cache_limit_bytes();
    out.cache_peak_upper_bytes = s.cache_peak_bytes;
    out.cache_misses = s.cache_misses;
    out.cache_evictions = s.cache_evictions;
    out.cache_allocated_blocks = s.cache_allocated_blocks;
    out.cache_admission_fallbacks = s.cache_admission_fallbacks;
    out.cold_blocks = s.cold_blocks;
    out.cold_read_bytes = s.cold_read_bytes;
    out.cold_read_us = s.cold_read_us;
    out.cold_cached_pages = s.cold_cached_pages;
    out.failed_blocks = s.failed_blocks;
    out.cold_unique_blocks = s.cold_unique_blocks;
    out.cold_reload_blocks = s.cold_reload_blocks;
    out.cold_unique_read_bytes = s.cold_unique_read_bytes;
    out.cold_reload_read_bytes = s.cold_reload_read_bytes;
    out.diagnostic_peak_upper_bytes = s.cold_read_diagnostic_bytes;
    out.cold_read_diagnostics_complete = s.cold_read_diagnostics_complete;
    return out;
}
void merge_archive_read_report(GpuPaintArchiveReadReport& out,
    const GpuPaintArchiveReadReport& part, bool concurrent = false) noexcept
{
    out.readers += part.readers;
    const auto peak = [concurrent](uint64_t a, uint64_t b) {
        return concurrent ? a + b : std::max(a, b);
    };
    out.cache_limit_bytes = peak(out.cache_limit_bytes, part.cache_limit_bytes);
    out.cache_peak_upper_bytes = peak(out.cache_peak_upper_bytes, part.cache_peak_upper_bytes);
    out.diagnostic_peak_upper_bytes = peak(out.diagnostic_peak_upper_bytes, part.diagnostic_peak_upper_bytes);
    out.cache_misses += part.cache_misses;
    out.cache_evictions += part.cache_evictions;
    out.cache_allocated_blocks += part.cache_allocated_blocks;
    out.cache_admission_fallbacks += part.cache_admission_fallbacks;
    out.cold_blocks += part.cold_blocks;
    out.cold_read_bytes += part.cold_read_bytes;
    out.cold_read_us += part.cold_read_us;
    out.cold_cached_pages += part.cold_cached_pages;
    out.failed_blocks += part.failed_blocks;
    out.cold_unique_blocks += part.cold_unique_blocks;
    out.cold_reload_blocks += part.cold_reload_blocks;
    out.cold_unique_read_bytes += part.cold_unique_read_bytes;
    out.cold_reload_read_bytes += part.cold_reload_read_bytes;
    out.cold_read_diagnostics_complete = out.cold_read_diagnostics_complete && part.cold_read_diagnostics_complete;
}
template<class Log>
void log_archive_read_report(Log& log, const GpuPaintArchiveReadReport& r,
    const char* scope = "remap_and_dependency_walk", const char* prefix = "reader_")
{
    log << " " << prefix << "policy=private_bounded_checkpoint_window_v1"
        << " " << prefix << "scope=" << scope
        << " " << prefix << "count=" << r.readers
        << " " << prefix << "cache_limit_bytes=" << r.cache_limit_bytes
        << " " << prefix << "cache_peak_upper_bytes=" << r.cache_peak_upper_bytes
        << " " << prefix << "peak_scope=parallel_phase_sum_upper"
        << " " << prefix << "cache_misses=" << r.cache_misses
        << " " << prefix << "cache_evictions=" << r.cache_evictions
        << " " << prefix << "cache_allocated_blocks=" << r.cache_allocated_blocks
        << " " << prefix << "cache_admission_fallbacks=" << r.cache_admission_fallbacks
        << " " << prefix << "cold_blocks=" << r.cold_blocks
        << " " << prefix << "cold_read_bytes=" << r.cold_read_bytes
        << " " << prefix << "cold_read_us=" << r.cold_read_us
        << " " << prefix << "cold_cached_pages=" << r.cold_cached_pages
        << " " << prefix << "cold_unique_blocks=" << r.cold_unique_blocks
        << " " << prefix << "cold_reload_blocks=" << r.cold_reload_blocks
        << " " << prefix << "cold_unique_read_bytes=" << r.cold_unique_read_bytes
        << " " << prefix << "cold_reload_read_bytes=" << r.cold_reload_read_bytes
        << " " << prefix << "diagnostic_peak_upper_bytes=" << r.diagnostic_peak_upper_bytes
        << " " << prefix << "cold_diagnostics_complete=" << r.cold_read_diagnostics_complete
        << " " << prefix << "failed_blocks=" << r.failed_blocks;
}
uint64_t mix64(uint64_t value)
{
    value ^= value >> 30u;
    value *= 0xbf58476d1ce4e5b9ull;
    value ^= value >> 27u;
    value *= 0x94d049bb133111ebull;
    return value ^ (value >> 31u);
}
uint64_t retained_add(uint64_t lhs, uint64_t rhs)
{
    return rhs > std::numeric_limits<uint64_t>::max() - lhs ?
        std::numeric_limits<uint64_t>::max() : lhs + rhs;
}
uint64_t retained_multiply(uint64_t lhs, uint64_t rhs)
{
    return lhs != 0u &&
            rhs > std::numeric_limits<uint64_t>::max() / lhs ?
        std::numeric_limits<uint64_t>::max() : lhs * rhs;
}
uint64_t archive_intrinsic_metadata_bytes(
    const GpuPaintWorkingPageArchive& archive)
{
    uint64_t bytes = 0u;
    bytes = retained_add(bytes, archive.roots.retained_directory_bytes());
    bytes = retained_add(bytes, retained_multiply(
        archive.root_directory.capacity(),
        sizeof(std::shared_ptr<const GpuPaintArchiveRootDirectoryPage>)));
    bytes = retained_add(bytes, retained_multiply(
        archive.blocks.capacity(),
        sizeof(std::shared_ptr<const GpuPaintWorkingPageArchive::Block>)));
    bytes = retained_add(bytes, retained_multiply(
        archive.cold_blocks.capacity(),
        sizeof(std::shared_ptr<const GpuPaintColdArchiveBlock>)));
    bytes = retained_add(bytes, retained_multiply(
        archive.canonical_live_blocks.capacity(), sizeof(uint8_t)));
    bytes = retained_add(bytes, retained_multiply(
        archive.canonical_replaced_roots.capacity(), sizeof(uint32_t)));
    bytes = retained_add(bytes, retained_multiply(
        archive.checkpoint_changed_root_indices.capacity(), sizeof(uint32_t)));
    bytes = retained_add(bytes, retained_multiply(
        archive.block_root_references.capacity(), sizeof(uint32_t)));
    bytes = retained_add(bytes, retained_multiply(
        archive.block_page_visits.capacity(), sizeof(uint64_t)));
    bytes = retained_add(bytes, retained_multiply(
        archive.root_block_reference_histogram.capacity(), sizeof(uint32_t)));
    return bytes;
}

uint64_t archive_metadata_bytes(
    const GpuPaintWorkingPageArchive& archive,
    uint64_t root_block_references)
{
    uint64_t bytes = archive_intrinsic_metadata_bytes(archive);
    bytes = retained_add(bytes, retained_multiply(
        root_block_references, sizeof(GpuPaintArchiveBlockReference)));
    uint64_t materialized_directory_pages = 0u;
    for (const auto& page : archive.root_directory)
        if (page != nullptr) ++materialized_directory_pages;
    bytes = retained_add(bytes, retained_multiply(
        materialized_directory_pages,
        sizeof(GpuPaintArchiveRootDirectoryPage)));
    return bytes;
}

std::shared_ptr<GpuPaintWorkingPageArchive> archive_prepare_clone(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& previous,
    bool inherit_manifest)
{
    auto next = archive_shared<GpuPaintWorkingPageArchive>();
    if (!previous) return next;
    // Only inherit persistent state. A fresh checkpoint replaces its manifest;
    // copying the previous model-sized manifest would allocate unused capacity.
    next->source_page_capacity = previous->source_page_capacity;
    next->source_root_count = previous->source_root_count;
    next->revision = previous->revision;
    next->roots = previous->roots;
    next->root_directory = previous->root_directory;
    next->blocks = previous->blocks;
    next->cold_blocks = previous->cold_blocks;
    next->canonical_source = previous->canonical_source;
    next->canonical_origin_token = previous->canonical_origin_token;
    next->cold_canonical_origin_token = previous->cold_canonical_origin_token;
    next->cold_origin = previous->cold_origin;
    next->canonical_live_blocks = previous->canonical_live_blocks;
    next->canonical_replaced_roots = previous->canonical_replaced_roots;
    if (inherit_manifest)
        next->checkpoint_changed_root_indices =
            previous->checkpoint_changed_root_indices;
    next->block_root_references = previous->block_root_references;
    next->block_page_visits = previous->block_page_visits;
    next->page_visit_counts_valid = previous->page_visit_counts_valid;
    next->root_block_reference_histogram =
        previous->root_block_reference_histogram;
    next->page_semantic_tree = previous->page_semantic_tree;
    next->max_root_block_references = previous->max_root_block_references;
    next->stable_page_end = previous->stable_page_end;
    next->sparse_scan_cursor = previous->sparse_scan_cursor;
    return next;
}

template<class Indices>
void merge_archive_root_indices(
    Indices& existing, const Indices& additions, uint32_t root_limit)
{
    // Both inputs are sorted and unique. Count the union before reserving, so
    // repeated roots cannot double retained manifest capacity at checkpoints.
    require(existing.size() <= root_limit && additions.size() <= root_limit);
    size_t previous_cursor = 0u, changed_cursor = 0u, common = 0u;
    while (previous_cursor < existing.size() &&
           changed_cursor < additions.size()) {
        if (existing[previous_cursor] < additions[changed_cursor])
            ++previous_cursor;
        else if (additions[changed_cursor] < existing[previous_cursor])
            ++changed_cursor;
        else {
            ++common;
            ++previous_cursor;
            ++changed_cursor;
        }
    }
    if (common == additions.size()) return;
    const size_t previous_size = existing.size();
    require(additions.size() - common <= root_limit &&
        previous_size <= root_limit - (additions.size() - common));
    const size_t final_size = previous_size + additions.size() - common;
    existing.reserve(final_size);
    existing.resize(final_size);
    previous_cursor = previous_size;
    changed_cursor = additions.size();
    size_t write_cursor = final_size;
    while (previous_cursor != 0u || changed_cursor != 0u) {
        if (changed_cursor == 0u ||
            (previous_cursor != 0u && existing[previous_cursor - 1u] >
                additions[changed_cursor - 1u])) {
            existing[--write_cursor] = existing[--previous_cursor];
        } else if (previous_cursor == 0u ||
            additions[changed_cursor - 1u] > existing[previous_cursor - 1u]) {
            existing[--write_cursor] = additions[--changed_cursor];
        } else {
            existing[--write_cursor] = additions[--changed_cursor];
            --previous_cursor;
        }
    }
    require(write_cursor == 0u);
}

struct PageSemanticRootContribution {
    uint64_t visible_xor = 0u;
    uint64_t visible_sum = 0u;
    uint64_t structure_xor = 0u;
    uint64_t structure_sum = 0u;
};

PageSemanticRootContribution page_semantic_root_contribution(
    uint32_t facet, const GpuPaintCanonicalRootDigest& root) noexcept
{
    const uint64_t keyed_facet = mix64(
        uint64_t(facet) + 0x9e3779b97f4a7c15ull);
    const uint64_t keyed_count = mix64(
        root.explicit_node_count + 0xd1b54a32d192ed03ull);
    PageSemanticRootContribution result;
    result.visible_xor = mix64(
        root.visible_hash ^ keyed_facet ^ keyed_count ^
        0x6a09e667f3bcc909ull);
    result.visible_sum = mix64(
        root.visible_hash + keyed_facet +
        (keyed_count ^ 0xbb67ae8584caa73bull));
    result.structure_xor = mix64(
        root.structure_hash ^ keyed_facet ^ keyed_count ^
        0x3c6ef372fe94f82bull);
    result.structure_sum = mix64(
        root.structure_hash + keyed_facet +
        (keyed_count ^ 0xa54ff53a5f1d36f1ull));
    return result;
}

GpuPaintCanonicalRootDigest page_semantic_default_root_digest(
    uint32_t facet, uint32_t state) noexcept
{
    auto digest = gpu_paint_begin_canonical_root_digest();
    gpu_paint_append_canonical_root_digest(
        digest, facet, 0u, 0u, 1u, state);
    return digest;
}

bool add_page_semantic_root(
    GpuPaintPageSemanticChunkNode& node, uint32_t facet,
    const GpuPaintCanonicalRootDigest& root) noexcept
{
    if (!root.valid() || node.root_count == UINT32_MAX ||
        root.explicit_node_count >
            std::numeric_limits<uint64_t>::max() - node.logical_node_count)
        return false;
    const auto contribution = page_semantic_root_contribution(facet, root);
    node.visible_xor ^= contribution.visible_xor;
    node.visible_sum += contribution.visible_sum;
    node.structure_xor ^= contribution.structure_xor;
    node.structure_sum += contribution.structure_sum;
    node.logical_node_count += root.explicit_node_count;
    ++node.root_count;
    return true;
}

bool replace_page_semantic_root(
    GpuPaintPageSemanticChunkNode& node, uint32_t facet,
    const GpuPaintCanonicalRootDigest& before,
    const GpuPaintCanonicalRootDigest& after) noexcept
{
    if (!before.valid() || !after.valid() ||
        node.logical_node_count < before.explicit_node_count ||
        after.explicit_node_count >
            std::numeric_limits<uint64_t>::max() -
                (node.logical_node_count - before.explicit_node_count))
        return false;
    const auto old_value = page_semantic_root_contribution(facet, before);
    const auto new_value = page_semantic_root_contribution(facet, after);
    node.visible_xor ^= old_value.visible_xor ^ new_value.visible_xor;
    node.visible_sum += new_value.visible_sum - old_value.visible_sum;
    node.structure_xor ^=
        old_value.structure_xor ^ new_value.structure_xor;
    node.structure_sum +=
        new_value.structure_sum - old_value.structure_sum;
    node.logical_node_count =
        node.logical_node_count - before.explicit_node_count +
        after.explicit_node_count;
    return true;
}

bool combine_page_semantic_nodes(
    const GpuPaintPageSemanticChunkNode& lhs,
    const GpuPaintPageSemanticChunkNode& rhs,
    GpuPaintPageSemanticChunkNode& out) noexcept
{
    if (rhs.logical_node_count >
            std::numeric_limits<uint64_t>::max() - lhs.logical_node_count ||
        rhs.root_count > UINT32_MAX - lhs.root_count)
        return false;
    out.visible_xor = lhs.visible_xor ^ rhs.visible_xor;
    out.visible_sum = lhs.visible_sum + rhs.visible_sum;
    out.structure_xor = lhs.structure_xor ^ rhs.structure_xor;
    out.structure_sum = lhs.structure_sum + rhs.structure_sum;
    out.logical_node_count =
        lhs.logical_node_count + rhs.logical_node_count;
    out.root_count = lhs.root_count + rhs.root_count;
    return true;
}

GpuPaintPageSemanticIdentityV2 page_semantic_identity(
    const GpuPaintPageSemanticChunkTree& tree,
    const GpuPaintPageSemanticChunkNode& root) noexcept
{
    GpuPaintPageSemanticIdentityV2 identity;
    identity.version = kGpuPaintPageSemanticIdentityVersion;
    identity.root_count = tree.root_count;
    identity.default_state = tree.default_state;
    identity.chunk_roots = tree.chunk_roots;
    const uint64_t metadata = mix64(
        uint64_t(tree.root_count) |
        (uint64_t(tree.default_state) << 32u));
    identity.visible_hash = mix64(
        root.visible_xor ^ mix64(root.visible_sum) ^ metadata ^
        mix64(root.logical_node_count + 0x243f6a8885a308d3ull));
    identity.structure_hash = mix64(
        root.structure_xor ^ mix64(root.structure_sum) ^
        mix64(metadata + 0x13198a2e03707344ull) ^
        mix64(root.logical_node_count + 0xa4093822299f31d0ull));
    identity.logical_node_count = root.logical_node_count;
    return identity;
}
}

// One immutable temporary file is shared by an entire frozen history graph.
// Reservation survives cancellation/publication until its final owner retires.
class GpuPaintColdArchiveFile {
public:
    static constexpr uint32_t cached_blocks = 8u;
    ~GpuPaintColdArchiveFile()
    {
#ifdef _WIN32
        if (m_handle != INVALID_HANDLE_VALUE) ::CloseHandle(m_handle);
#else
        if (m_file) std::fclose(m_file);
#endif
        if (m_reserved) cold_disk_reserved().fetch_sub(m_reserved, std::memory_order_relaxed);
    }
    bool create(uint64_t bytes)
    {
        if (bytes == 0u || bytes > cold_disk_quota) return false;
        auto& ledger = cold_disk_reserved();
        uint64_t used = ledger.load(std::memory_order_relaxed);
        for (;;) {
            if (used > cold_disk_quota || bytes > cold_disk_quota - used) return false;
            if (ledger.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed)) break;
        }
        m_reserved = bytes;
#ifdef _WIN32
        wchar_t directory[MAX_PATH], path[MAX_PATH];
        const DWORD length = ::GetTempPathW(MAX_PATH, directory);
        if (length == 0u || length >= MAX_PATH ||
            ::GetTempFileNameW(directory, L"gph", 0u, path) == 0u) return false;
        m_handle = ::CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0u, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (m_handle == INVALID_HANDLE_VALUE) {
            ::DeleteFileW(path); // Only the file just reserved by GetTempFileNameW.
            return false;
        }
#else
        m_file = std::tmpfile();
        if (!m_file) return false;
#endif
        return true;
    }
    bool write(uint64_t offset, const GpuPaintWorkingPageArchive::Block& block)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const uint64_t bytes = uint64_t(block.size()) * sizeof(GpuPaintArchivePage);
        if (m_sealed || bytes == 0u || offset > m_reserved || bytes > m_reserved - offset || !seek(offset))
            return false;
#ifdef _WIN32
        DWORD written = 0u;
        return ::WriteFile(m_handle, block.data(), static_cast<DWORD>(bytes), &written, nullptr) && written == bytes;
#else
        return std::fwrite(block.data(), 1u, static_cast<size_t>(bytes), m_file) == bytes;
#endif
    }
    bool seal()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
#ifdef _WIN32
        if (!::FlushFileBuffers(m_handle)) return false;
        LARGE_INTEGER length;
        if (!::GetFileSizeEx(m_handle, &length) || length.QuadPart < 0 ||
            uint64_t(length.QuadPart) != m_reserved) return false;
#else
        if (std::fflush(m_file) != 0 || ::fseeko(m_file, 0, SEEK_END) != 0 ||
            ::ftello(m_file) < 0 || uint64_t(::ftello(m_file)) != m_reserved) return false;
#endif
        m_sealed = true;
        return true;
    }
    uint64_t retained_bytes() const noexcept
    {
        return sizeof(*this) + 32u + uint64_t(cached_blocks) *
            (sizeof(GpuPaintWorkingPageArchive::Block) + 64u +
             uint64_t(kGpuPaintArchivePagesPerBlock) * sizeof(GpuPaintArchivePage));
    }
    uint64_t disk_bytes() const noexcept { return m_reserved; }
    bool read(uint64_t offset, uint32_t pages, uint64_t checksum,
        GpuPaintWorkingPageArchive::Block& out) noexcept
    {
        try {
            std::lock_guard<std::mutex> lock(m_mutex);
            return read_locked(offset, pages, checksum, out);
        } catch (...) { return false; }
    }
    std::shared_ptr<const GpuPaintWorkingPageArchive::Block> load(
        uint64_t offset, uint32_t pages, uint64_t checksum) noexcept
    {
        try {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& entry : m_cache)
                if (entry.valid && entry.offset == offset && entry.checksum == checksum &&
                    entry.payload && entry.payload->size() == pages)
                    return entry.payload;
            uint32_t target = m_next_cache_slot;
            for (uint32_t n = 0u; n < cached_blocks; ++n) {
                const uint32_t index = (m_next_cache_slot + n) % cached_blocks;
                if (!m_cache[index].payload || m_cache[index].payload.use_count() == 1u) {
                    target = index; break;
                }
            }
            auto& entry = m_cache[target];
            if (entry.payload && entry.payload.use_count() != 1u) return {};
            entry.valid = false;
            if (!entry.payload) {
                entry.payload.reset();
                entry.payload = archive_shared<GpuPaintWorkingPageArchive::Block>();
            }
            if (!read_locked(offset, pages, checksum, *entry.payload)) return {};
            entry.offset = offset;
            entry.checksum = checksum;
            entry.valid = true;
            m_next_cache_slot = (target + 1u) % cached_blocks;
            return entry.payload;
        } catch (...) { return {}; }
    }
private:
    bool seek(uint64_t offset)
    {
#ifdef _WIN32
        if (m_handle == INVALID_HANDLE_VALUE || offset > uint64_t(INT64_MAX)) return false;
        LARGE_INTEGER position;
        position.QuadPart = static_cast<LONGLONG>(offset);
        return ::SetFilePointerEx(m_handle, position, nullptr, FILE_BEGIN) != 0;
#else
        return m_file && offset <= uint64_t(std::numeric_limits<off_t>::max()) &&
            ::fseeko(m_file, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
    }
    bool read_locked(uint64_t offset, uint32_t pages, uint64_t checksum,
        GpuPaintWorkingPageArchive::Block& out)
    {
        const uint64_t bytes = uint64_t(pages) * sizeof(GpuPaintArchivePage);
        if (!m_sealed || pages == 0u || pages > kGpuPaintArchivePagesPerBlock ||
            offset > m_reserved || bytes > m_reserved - offset || !seek(offset)) return false;
        out.reserve(kGpuPaintArchivePagesPerBlock);
        out.resize(pages);
#ifdef _WIN32
        DWORD read = 0u;
        if (!::ReadFile(m_handle, out.data(), static_cast<DWORD>(bytes), &read, nullptr) || read != bytes) {
            out.clear();
            return false;
        }
#else
        if (std::fread(out.data(), 1u, static_cast<size_t>(bytes), m_file) != bytes) {
            out.clear();
            return false;
        }
#endif
        if (cold_block_checksum(out) != checksum) {
            out.clear();
            return false;
        }
        return true;
    }
    struct CachedBlock {
        uint64_t offset = 0u, checksum = 0u;
        std::shared_ptr<GpuPaintWorkingPageArchive::Block> payload;
        bool valid = false;
    };
    std::mutex m_mutex;
    std::array<CachedBlock, cached_blocks> m_cache;
    uint32_t m_next_cache_slot = 0u;
    uint64_t m_reserved = 0u;
    bool m_sealed = false;
#ifdef _WIN32
    HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
    std::FILE* m_file = nullptr;
#endif
};

uint64_t GpuPaintColdArchiveBlock::retained_bytes() const noexcept
{
    return sizeof(*this) + 32u;
}

uint64_t GpuPaintColdArchiveBlock::storage_retained_bytes() const noexcept
{
    return m_file ? m_file->retained_bytes() : 0u;
}

uint64_t GpuPaintColdArchiveBlock::storage_disk_bytes() const noexcept
{
    return m_file ? m_file->disk_bytes() : 0u;
}

bool GpuPaintColdArchiveBlock::read_block(GpuPaintWorkingPageArchive::Block& out) const noexcept
{
    return m_file && m_file->read(m_offset, m_pages, m_checksum, out);
}

std::shared_ptr<const GpuPaintWorkingPageArchive::Block>
GpuPaintColdArchiveBlock::load_block() const noexcept
{
    return m_file ? m_file->load(m_offset, m_pages, m_checksum) : nullptr;
}

bool GpuPaintWorkingPageArchive::verified_exact_cold_rebind_of(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& original) const noexcept
{
    if (!original || original.get() == this) return false;
    const auto same_owner = [](const auto& lhs, const auto& rhs) noexcept {
        return lhs.get() == rhs.get() && !lhs.owner_before(rhs) && !rhs.owner_before(lhs);
    };
    const auto origin = cold_origin.lock();
    if (!same_owner(origin, original) ||
        source_page_capacity != original->source_page_capacity ||
        source_root_count != original->source_root_count || revision != original->revision ||
        stable_page_end != original->stable_page_end ||
        !same_owner(canonical_source, original->canonical_source) ||
        !same_owner(canonical_origin_token, original->canonical_origin_token) ||
        !same_owner(page_semantic_tree, original->page_semantic_tree) ||
        roots.size() != original->roots.size() ||
        roots.block_owners().size() != original->roots.block_owners().size() ||
        root_directory.size() != original->root_directory.size() ||
        blocks.size() != original->blocks.size() || cold_blocks.size() != blocks.size() ||
        original->cold_blocks.size() > original->blocks.size() ||
        canonical_live_blocks.size() != original->canonical_live_blocks.size() ||
        !std::equal(canonical_live_blocks.begin(), canonical_live_blocks.end(),
                    original->canonical_live_blocks.begin())) return false;
    const auto& expected_cold_token = original->canonical_source ?
        original->canonical_origin_token : original->cold_canonical_origin_token;
    if (!same_owner(cold_canonical_origin_token, expected_cold_token)) return false;
    for (size_t i = 0u; i < roots.block_owners().size(); ++i)
        if (!same_owner(roots.block_owners()[i], original->roots.block_owners()[i])) return false;
    for (size_t i = 0u; i < root_directory.size(); ++i)
        if (!same_owner(root_directory[i], original->root_directory[i])) return false;
    for (size_t i = 0u; i < blocks.size(); ++i) {
        const auto& before = original->blocks[i];
        const auto& after = blocks[i];
        const auto old_cold = i < original->cold_blocks.size() ? original->cold_blocks[i] : nullptr;
        if (before) {
            if (after) {
                if (!same_owner(after, before) || !same_owner(cold_blocks[i], old_cold)) return false;
            } else {
                const auto& cold = cold_blocks[i];
                if (!cold || cold->page_count() != before->size() ||
                    !cold->verified_exact_raw_origin(before, before.get())) return false;
            }
        } else if (after || !same_owner(cold_blocks[i], old_cold)) return false;
    }
    return true;
}

bool GpuPaintWorkingPageArchive::prepare_cold_history(
    const std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>>& archives,
    const std::shared_ptr<const std::atomic<bool>>& cancel,
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>>& out) noexcept
{
    const char* stage = "index";
    try {
        // Bound new metadata, descriptor maps and verification scratch, in
        // addition to the global ledger. Shared frozen payloads remain charged
        // to their existing owners until the publication transaction commits.
        SurfacePaintHostMemoryScope memory(uint64_t(128u) << 20u);
        const auto check_cancelled = [&] {
            require(!cancel || !cancel->load(std::memory_order_relaxed));
        };
        using BlockEntry = std::pair<const Block* const, std::shared_ptr<GpuPaintColdArchiveBlock>>;
        std::unordered_map<const Block*, std::shared_ptr<GpuPaintColdArchiveBlock>,
            std::hash<const Block*>, std::equal_to<const Block*>,
            SurfacePaintHostAllocator<BlockEntry, SurfacePaintHostMemoryKind::Archive>> block_index;
        uint64_t disk_bytes = 0u;
        for (const auto& archive : archives) {
            check_cancelled();
            require(archive != nullptr);
            for (const auto& block : archive->blocks) {
                check_cancelled();
                if (!block) continue;
                const auto inserted = block_index.emplace(block.get(), nullptr);
                if (!inserted.second) continue;
                require(!block->empty() && block->size() <= kGpuPaintArchivePagesPerBlock);
                auto descriptor = archive_shared<GpuPaintColdArchiveBlock>();
                descriptor->m_raw_origin = block;
                descriptor->m_raw_origin_address = block.get();
                inserted.first->second = std::move(descriptor);
                disk_bytes = retained_add(disk_bytes, uint64_t(block->size()) * sizeof(GpuPaintArchivePage));
            }
        }
        std::shared_ptr<GpuPaintColdArchiveFile> file;
        if (disk_bytes != 0u) {
            stage = "disk_reservation";
            file = archive_shared<GpuPaintColdArchiveFile>();
            require(file->create(disk_bytes));
            stage = "write";
            uint64_t offset = 0u;
            for (auto& entry : block_index) {
                check_cancelled();
                auto& descriptor = entry.second;
                descriptor->m_file = file;
                descriptor->m_offset = offset;
                descriptor->m_pages = static_cast<uint32_t>(entry.first->size());
                descriptor->m_checksum = cold_block_checksum(*entry.first);
                require(file->write(offset, *entry.first));
                offset += uint64_t(entry.first->size()) * sizeof(GpuPaintArchivePage);
            }
            require(offset == disk_bytes && file->seal());
            stage = "verify";
            Block scratch;
            for (const auto& entry : block_index) {
                check_cancelled();
                require(entry.second->read_block(scratch) && scratch.size() == entry.first->size() &&
                    std::memcmp(scratch.data(), entry.first->data(),
                        scratch.size() * sizeof(GpuPaintArchivePage)) == 0);
                entry.second->m_exact_origin_verified = true;
            }
        }
        stage = "clone";
        using ArchiveEntry = std::pair<const GpuPaintWorkingPageArchive* const,
            std::shared_ptr<const GpuPaintWorkingPageArchive>>;
        std::unordered_map<const GpuPaintWorkingPageArchive*,
            std::shared_ptr<const GpuPaintWorkingPageArchive>,
            std::hash<const GpuPaintWorkingPageArchive*>,
            std::equal_to<const GpuPaintWorkingPageArchive*>,
            SurfacePaintHostAllocator<ArchiveEntry, SurfacePaintHostMemoryKind::Archive>> archive_index;
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> result;
        result.reserve(archives.size());
        for (const auto& archive : archives) {
            check_cancelled();
            const auto found = archive_index.find(archive.get());
            if (found != archive_index.end()) { result.push_back(found->second); continue; }
            if (std::none_of(archive->blocks.begin(), archive->blocks.end(),
                    [](const auto& block) { return block != nullptr; })) {
                archive_index.emplace(archive.get(), archive);
                result.push_back(archive);
                continue;
            }
            auto cold = archive_shared<GpuPaintWorkingPageArchive>(*archive);
            cold->cold_origin = archive;
            if (archive->canonical_source)
                cold->cold_canonical_origin_token = archive->canonical_origin_token;
            cold->cold_blocks.resize(cold->blocks.size());
            cold->host_bytes = 0u;
            for (size_t i = 0u; i < cold->blocks.size(); ++i) {
                check_cancelled();
                if (!cold->blocks[i]) continue;
                const auto entry = block_index.find(cold->blocks[i].get());
                require(entry != block_index.end() && entry->second);
                cold->cold_blocks[i] = entry->second;
                cold->blocks[i].reset();
            }
            // Add only the new descriptor vector capacity. Existing metadata
            // already contains the root/reference accounting prepared upstream.
            const uint64_t old_cold_capacity = retained_multiply(
                archive->cold_blocks.capacity(),
                sizeof(std::shared_ptr<const GpuPaintColdArchiveBlock>));
            const uint64_t new_cold_capacity = retained_multiply(
                cold->cold_blocks.capacity(),
                sizeof(std::shared_ptr<const GpuPaintColdArchiveBlock>));
            if (new_cold_capacity > old_cold_capacity)
                cold->retained_metadata_bytes = retained_add(
                    cold->retained_metadata_bytes,
                    new_cold_capacity - old_cold_capacity);
            archive_index.emplace(archive.get(), cold);
            result.push_back(std::move(cold));
        }
        check_cancelled();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_cold_history result=prepared archives=" << archives.size()
                << " unique_raw_blocks=" << block_index.size() << " disk_bytes=" << disk_bytes
                << " disk_reserved_bytes=" << cold_disk_reserved().load(std::memory_order_relaxed)
                << " disk_quota_bytes=" << cold_disk_quota << " verified_exact_bytes=1"
                << " prepare_host_peak_charged_bytes=" << memory.peak_bytes
                << " prepare_host_limit_bytes=" << memory.limit_bytes;
        });
        require(memory.valid);
        // Close before handing owners to another thread or retiring out.
        memory.close();
        out.swap(result);
        return true;
    } catch (...) {
        try {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_cold_history result=rejected stage=" << stage
                    << " cancelled=" << PaintProfiling::bool_flag(cancel && cancel->load(std::memory_order_relaxed))
                    << " disk_reserved_bytes=" << cold_disk_reserved().load(std::memory_order_relaxed)
                    << " disk_quota_bytes=" << cold_disk_quota;
            });
        } catch (...) {}
        return false;
    }
}

void GpuPaintArchiveRootTable::reserve(size_t roots)
{
    const size_t blocks = roots / kGpuPaintArchiveRootsPerBlock +
        (roots % kGpuPaintArchiveRootsPerBlock != 0u);
    m_blocks.reserve(blocks);
}

GpuPaintArchiveRootTable::Block&
GpuPaintArchiveRootTable::writable_block(size_t block_index)
{
    require(block_index < m_blocks.size() &&
        m_blocks[block_index] != nullptr);
    if (!m_blocks[block_index].unique()) {
        auto replacement = archive_shared<Block>();
        replacement->reserve(kGpuPaintArchiveRootsPerBlock);
        replacement->assign(
            m_blocks[block_index]->begin(),
            m_blocks[block_index]->end());
        m_blocks[block_index] = std::move(replacement);
    }
    return *m_blocks[block_index];
}

void GpuPaintArchiveRootTable::push_back(GpuPaintArchiveRoot root)
{
    const size_t block_index = m_size / kGpuPaintArchiveRootsPerBlock;
    const size_t block_offset = m_size % kGpuPaintArchiveRootsPerBlock;
    if (block_offset == 0u) {
        require(block_index == m_blocks.size());
        auto block = archive_shared<Block>();
        block->reserve(kGpuPaintArchiveRootsPerBlock);
        m_blocks.push_back(std::move(block));
    }
    Block& block = writable_block(block_index);
    require(block.size() == block_offset);
    block.push_back(std::move(root));
    ++m_size;
}

const GpuPaintArchiveRoot& GpuPaintArchiveRootTable::operator[](
    size_t index) const
{
    require(index < m_size);
    const size_t block_index = index / kGpuPaintArchiveRootsPerBlock;
    const size_t block_offset = index % kGpuPaintArchiveRootsPerBlock;
    require(block_index < m_blocks.size() &&
        m_blocks[block_index] != nullptr &&
        block_offset < m_blocks[block_index]->size());
    return (*m_blocks[block_index])[block_offset];
}

GpuPaintArchiveRoot& GpuPaintArchiveRootTable::operator[](size_t index)
{
    require(index < m_size);
    const size_t block_index = index / kGpuPaintArchiveRootsPerBlock;
    const size_t block_offset = index % kGpuPaintArchiveRootsPerBlock;
    Block& block = writable_block(block_index);
    require(block_offset < block.size());
    return block[block_offset];
}

const GpuPaintArchiveRoot& GpuPaintArchiveRootTable::back() const
{
    require(m_size != 0u);
    return (*this)[m_size - 1u];
}

GpuPaintArchiveRoot& GpuPaintArchiveRootTable::back()
{
    require(m_size != 0u);
    return (*this)[m_size - 1u];
}

uint64_t GpuPaintArchiveRootTable::retained_directory_bytes() const noexcept
{
    return retained_multiply(
        m_blocks.capacity(), sizeof(BlockDirectory::value_type));
}

bool GpuPaintCanonicalRootDigest::valid() const noexcept
{
    return version == kGpuPaintCanonicalRootDigestVersion &&
        explicit_node_count != 0u;
}

bool GpuPaintCanonicalRootDigest::operator==(
    const GpuPaintCanonicalRootDigest& other) const noexcept
{
    return version == other.version && visible_hash == other.visible_hash &&
        structure_hash == other.structure_hash &&
        explicit_node_count == other.explicit_node_count;
}

GpuPaintCanonicalRootDigest gpu_paint_begin_canonical_root_digest() noexcept
{
    GpuPaintCanonicalRootDigest result;
    result.version = kGpuPaintCanonicalRootDigestVersion;
    // Distinct domains prevent the two evidence lanes from sharing the same
    // accumulator state; validity is carried by version plus exact node count.
    result.visible_hash = 0x4f8d29c7a15b63e1ull;
    result.structure_hash = 0xb6e13a94d0275fc9ull;
    return result;
}

void gpu_paint_append_canonical_root_digest(
    GpuPaintCanonicalRootDigest& digest, uint32_t facet, uint16_t level,
    uint64_t child_path, uint32_t node_kind, uint32_t state) noexcept
{
    if (digest.version != kGpuPaintCanonicalRootDigestVersion)
        digest = gpu_paint_begin_canonical_root_digest();
    // Pack the bounded fields without collision, then mix the independent
    // child path and visible state. This stays order-independent but avoids a
    // byte-at-a-time hash loop in every drag checkpoint dependency visit.
    const uint64_t descriptor = uint64_t(facet) |
        (uint64_t(level) << 32u) | (uint64_t(node_kind) << 48u);
    const uint64_t structure = mix64(
        mix64(descriptor + 0x9e3779b97f4a7c15ull) ^
        mix64(child_path + 0xd1b54a32d192ed03ull));
    const uint64_t visible = mix64(
        structure ^ mix64(uint64_t(state) + 0x94d049bb133111ebull));
    // A valid hierarchy contains each logical key exactly once, and exact
    // node count is compared separately.
    digest.structure_hash ^= structure;
    digest.visible_hash ^= visible;
    ++digest.explicit_node_count;
}

bool GpuPaintPageSemanticIdentityV2::valid() const noexcept
{
    return version == kGpuPaintPageSemanticIdentityVersion &&
        root_count != 0u &&
        surface_paint_hierarchy_state_code_is_valid(default_state) &&
        chunk_roots == kGpuPaintPageSemanticChunkRoots &&
        visible_hash != 0u && structure_hash != 0u &&
        logical_node_count >= root_count;
}

bool GpuPaintPageSemanticIdentityV2::operator==(
    const GpuPaintPageSemanticIdentityV2& other) const noexcept
{
    return version == other.version && root_count == other.root_count &&
        default_state == other.default_state &&
        chunk_roots == other.chunk_roots &&
        visible_hash == other.visible_hash &&
        structure_hash == other.structure_hash &&
        logical_node_count == other.logical_node_count;
}

bool GpuPaintPageSemanticChunkTree::valid() const noexcept
{
    if (version != kGpuPaintPageSemanticChunkTreeVersion ||
        root_count == 0u ||
        !surface_paint_hierarchy_state_code_is_valid(default_state) ||
        chunk_roots != kGpuPaintPageSemanticChunkRoots ||
        chunk_count != root_count / chunk_roots +
            (root_count % chunk_roots != 0u) ||
        leaf_base == 0u || (leaf_base & (leaf_base - 1u)) != 0u ||
        leaf_base < chunk_count ||
        nodes.size() != size_t(leaf_base) * 2u ||
        nodes[1u].root_count != root_count ||
        nodes[1u].logical_node_count < root_count ||
        !identity.valid())
        return false;
    const auto expected_identity = page_semantic_identity(*this, nodes[1u]);
    return identity.root_count == root_count &&
        identity.default_state == default_state &&
        identity.chunk_roots == chunk_roots &&
        identity.logical_node_count == nodes[1u].logical_node_count &&
        identity == expected_identity;
}

uint64_t GpuPaintPageSemanticChunkTree::retained_bytes() const noexcept
{
    return retained_add(sizeof(GpuPaintPageSemanticChunkTree),
        retained_multiply(nodes.capacity(),
            sizeof(GpuPaintPageSemanticChunkNode)));
}

bool GpuPaintPageSemanticChunkTreeBuilder::begin_default(
    uint32_t root_count, uint32_t default_state) noexcept
{
    try {
        m_tree.reset();
        if (root_count == 0u ||
            !surface_paint_hierarchy_state_code_is_valid(default_state))
            return false;
        const uint32_t chunk_count =
            root_count / kGpuPaintPageSemanticChunkRoots +
            (root_count % kGpuPaintPageSemanticChunkRoots != 0u);
        uint32_t leaf_base = 1u;
        while (leaf_base < chunk_count) {
            if (leaf_base > UINT32_MAX / 2u) return false;
            leaf_base *= 2u;
        }
        auto tree = archive_shared<GpuPaintPageSemanticChunkTree>();
        tree->version = kGpuPaintPageSemanticChunkTreeVersion;
        tree->root_count = root_count;
        tree->default_state = default_state;
        tree->chunk_roots = kGpuPaintPageSemanticChunkRoots;
        tree->chunk_count = chunk_count;
        tree->leaf_base = leaf_base;
        tree->nodes.resize(size_t(leaf_base) * 2u);
        for (uint32_t facet = 0u; facet < root_count; ++facet) {
            const uint32_t chunk = facet / tree->chunk_roots;
            auto& leaf = tree->nodes[tree->leaf_base + chunk];
            if (!add_page_semantic_root(
                    leaf, facet,
                    page_semantic_default_root_digest(
                        facet, default_state)))
                return false;
        }
        m_tree = std::move(tree);
        return true;
    } catch (...) {
        m_tree.reset();
        return false;
    }
}

bool GpuPaintPageSemanticChunkTreeBuilder::begin_from(
    const std::shared_ptr<const GpuPaintPageSemanticChunkTree>& baseline)
    noexcept
{
    try {
        m_tree.reset();
        if (!baseline || !baseline->valid()) return false;
        m_tree = archive_shared<GpuPaintPageSemanticChunkTree>(*baseline);
        return true;
    } catch (...) {
        m_tree.reset();
        return false;
    }
}

bool GpuPaintPageSemanticChunkTreeBuilder::replace_root(
    uint32_t facet, const GpuPaintCanonicalRootDigest& before,
    const GpuPaintCanonicalRootDigest& after) noexcept
{
    if (!m_tree || facet >= m_tree->root_count ||
        m_tree->chunk_roots == 0u || m_tree->leaf_base == 0u)
        return false;
    const uint32_t chunk = facet / m_tree->chunk_roots;
    if (chunk >= m_tree->chunk_count ||
        size_t(m_tree->leaf_base + chunk) >= m_tree->nodes.size())
        return false;
    return replace_page_semantic_root(
        m_tree->nodes[m_tree->leaf_base + chunk], facet, before, after);
}

std::shared_ptr<const GpuPaintPageSemanticChunkTree>
GpuPaintPageSemanticChunkTreeBuilder::finish() noexcept
{
    try {
        if (!m_tree || m_tree->leaf_base == 0u ||
            m_tree->nodes.size() != size_t(m_tree->leaf_base) * 2u)
            return {};
        for (uint32_t parent = m_tree->leaf_base - 1u;
             parent != 0u; --parent) {
            if (!combine_page_semantic_nodes(
                    m_tree->nodes[parent * 2u],
                    m_tree->nodes[parent * 2u + 1u],
                    m_tree->nodes[parent])) {
                m_tree.reset();
                return {};
            }
        }
        m_tree->identity = page_semantic_identity(
            *m_tree, m_tree->nodes[1u]);
        if (!m_tree->valid()) {
            m_tree.reset();
            return {};
        }
        std::shared_ptr<const GpuPaintPageSemanticChunkTree> result =
            std::move(m_tree);
        return result;
    } catch (...) {
        m_tree.reset();
        return {};
    }
}

uint32_t GpuPaintWorkingPageArchive::root_locality_target(const GpuPaintArchiveRoot& root) const noexcept
{
    if (!page_visit_counts_valid || block_page_visits.size() != blocks.size() ||
        block_root_references.size() != blocks.size() || !root.blocks || root.blocks->empty())
        return kGpuPaintArchiveRootLocalityTarget;
    uint64_t visits = 0u;
    uint32_t previous_block = invalid;
    for (const auto& reference : *root.blocks) {
        if (reference.block >= blocks.size() || reference.page_visits == 0u ||
            block_root_references[reference.block] == 0u ||
            block_page_visits[reference.block] < reference.page_visits ||
            (previous_block != invalid && reference.block <= previous_block) ||
            reference.page_visits > UINT64_MAX - visits)
            return kGpuPaintArchiveRootLocalityTarget;
        visits += reference.page_visits;
        previous_block = reference.block;
    }
    // prepare() appends all selected roots to one added-block stream. A root
    // can begin in its predecessor's partial block; ceil(visits / block) + 1
    // bounds a complete pack without claiming that visits are unique pages.
    const uint64_t packed_blocks = visits / kGpuPaintArchivePagesPerBlock +
        (visits % kGpuPaintArchivePagesPerBlock != 0u);
    return static_cast<uint32_t>(std::max<uint64_t>(kGpuPaintArchiveRootLocalityTarget,
        std::min<uint64_t>(kGpuPaintArchiveWorkingPinGuarantee, packed_blocks + 1u)));
}

GpuPaintArchiveSealedBrushProgress GpuPaintWorkingPageArchive::sealed_brush_progress(
    const GpuPaintArchiveSealedBrushBounds& bounds) const noexcept
{
    if (!bounds.complete || bounds.unit_count == 0u || bounds.maximum_unit_roots == 0u ||
        bounds.source_root_count != source_root_count || source_root_count == 0u ||
        source_root_count > GpuPaintArchiveSealedBrushBounds::max_source_facets ||
        bounds.maximum_unit_roots > source_root_count || roots.empty() || roots.size() > source_root_count ||
        blocks.size() > UINT32_MAX || !page_visit_counts_valid ||
        block_root_references.size() != blocks.size() || block_page_visits.size() != blocks.size() ||
        !page_semantic_tree || !page_semantic_tree->valid() ||
        page_semantic_tree->identity.root_count != source_root_count)
        return {};

    uint32_t selected_facets = 0u;
    for (uint32_t facet = 0u; facet < GpuPaintArchiveSealedBrushBounds::max_source_facets; ++facet) {
        if ((bounds.facet_bits[facet / 64u] & (uint64_t{1} << (facet % 64u))) == 0u) continue;
        if (facet >= source_root_count) return {};
        ++selected_facets;
    }
    if (selected_facets < bounds.maximum_unit_roots ||
        uint64_t(selected_facets) > uint64_t(bounds.unit_count) * bounds.maximum_unit_roots) return {};

    // Validate storage before using the root-table accessor, which may throw
    // for malformed storage. Borrow every owner; no refcount changes or I/O.
    const auto& owners = roots.block_owners();
    if (owners.size() != (roots.size() + kGpuPaintArchiveRootsPerBlock - 1u) / kGpuPaintArchiveRootsPerBlock ||
        root_directory.size() != (source_root_count + kGpuPaintArchiveRootDirectoryPageSize - 1u) /
            kGpuPaintArchiveRootDirectoryPageSize)
        return {};
    for (size_t page = 0u; page < owners.size(); ++page)
        if (!owners[page] || owners[page]->size() != std::min<size_t>(kGpuPaintArchiveRootsPerBlock,
                roots.size() - page * kGpuPaintArchiveRootsPerBlock)) return {};
    for (const auto& directory : root_directory)
        if (!directory) return {};

    std::array<uint64_t, 16> seen{};
    std::array<uint32_t, kGpuPaintArchiveWorkingCacheBlocks + 1u> histogram{};
    uint32_t maximum = 0u;
    uint64_t references = 0u, visits = 0u;
    for (size_t index = 0u; index < roots.size(); ++index) {
        const auto& root = (*owners[index / kGpuPaintArchiveRootsPerBlock])[index % kGpuPaintArchiveRootsPerBlock];
        if (root.facet >= source_root_count || !root.logical_digest.valid() ||
            (*root_directory[root.facet / kGpuPaintArchiveRootDirectoryPageSize])[
                root.facet % kGpuPaintArchiveRootDirectoryPageSize] != index)
            return {};
        const uint64_t bit = uint64_t{1} << (root.facet % 64u);
        auto& word = seen[root.facet / 64u];
        if (word & bit) return {};
        word |= bit;
        if (!gpu_paint_sparse_node_tag_valid(root.node[1])) return {};
        if (mixed(root.node) ? root.node[0u] != 255u || root.node[2u] == invalid || root.node[3u] == 0u :
                (root.node[1u] & 7u) != 1u || !surface_paint_hierarchy_state_code_is_valid(root.node[0u]) ||
                root.node[2u] != invalid || root.node[3u] != 0u)
            return {};
        const size_t count = root.blocks ? root.blocks->size() : 0u;
        if (mixed(root.node) && root.node[2u] >= source_page_capacity &&
            (count == 0u || std::none_of(root.blocks->begin(), root.blocks->end(), [&](const auto& reference) {
                return reference.block == (root.node[2u] - source_page_capacity) / kGpuPaintArchivePagesPerBlock;
            }))) return {};
        if (count > kGpuPaintArchiveWorkingCacheBlocks ||
            (blocks.size() > kGpuPaintArchiveWorkingCacheBlocks && count > kGpuPaintArchiveWorkingPinGuarantee))
            return {};
        maximum = std::max(maximum, static_cast<uint32_t>(count));
        ++histogram[count];
        uint32_t previous = invalid;
        if (root.blocks) for (const auto& reference : *root.blocks) {
            if (reference.block >= blocks.size() || reference.page_visits == 0u ||
                (previous != invalid && reference.block <= previous) ||
                block_root_references[reference.block] == 0u ||
                block_page_visits[reference.block] < reference.page_visits ||
                !has_block(reference.block) || reference.page_visits > UINT64_MAX - visits)
                return {};
            previous = reference.block;
            ++references; visits += reference.page_visits;
        }
    }
    for (uint32_t facet = 0u; facet < source_root_count; ++facet) {
        const uint32_t index = (*root_directory[facet / kGpuPaintArchiveRootDirectoryPageSize])[
            facet % kGpuPaintArchiveRootDirectoryPageSize];
        if (index != invalid && (index >= roots.size() ||
                (*owners[index / kGpuPaintArchiveRootsPerBlock])[index % kGpuPaintArchiveRootsPerBlock].facet != facet))
            return {};
    }
    for (size_t word = 0u; word < seen.size(); ++word)
        if ((seen[word] & bounds.facet_bits[word]) != bounds.facet_bits[word]) return {};
    if (maximum != max_root_block_references || root_block_reference_histogram.size() <= maximum)
        return {};
    for (size_t count = 0u; count < root_block_reference_histogram.size(); ++count)
        if (root_block_reference_histogram[count] != (count < histogram.size() ? histogram[count] : 0u)) return {};
    uint64_t total_references = 0u, total_visits = 0u;
    for (size_t block = 0u; block < blocks.size(); ++block) {
        if (block_root_references[block] > roots.size() ||
            (block_root_references[block] == 0u) != (block_page_visits[block] == 0u) ||
            block_page_visits[block] > UINT64_MAX - total_visits)
            return {};
        total_references += block_root_references[block]; total_visits += block_page_visits[block];
    }
    if (total_references != references || total_visits != visits) return {};

    const uint32_t capacity = static_cast<uint32_t>(std::min<size_t>(blocks.size(), kGpuPaintArchiveWorkingCacheBlocks));
    const uint32_t reserve = blocks.size() <= capacity ? 0u : maximum;
    const uint64_t required = uint64_t(bounds.maximum_unit_roots) * maximum;
    if (reserve > capacity || required > capacity - reserve) return {};
    return {true, capacity, reserve, static_cast<uint32_t>(required)};
}

GpuPaintArchiveAddressCapacityPlan gpu_paint_archive_address_capacity_plan(
    uint64_t source_roots, uint64_t root_records, uint64_t source_pages,
    uint64_t archive_blocks, GpuPaintArchiveAddressing addressing) noexcept
{
    GpuPaintArchiveAddressCapacityPlan result;
    result.addressing = addressing;
    if (addressing != GpuPaintArchiveAddressing::FlatFragment &&
        addressing != GpuPaintArchiveAddressing::BlockPaged) return result;
    result.word_limit = addressing == GpuPaintArchiveAddressing::FlatFragment ?
        uint64_t(std::numeric_limits<int32_t>::max()) : uint64_t(UINT32_MAX);
    // Frontier records store slot*4+child and compare page_capacity*4.
    // This rollout also keeps uint32 virtual-word statistics and the existing
    // conservative one-block lookahead reserve; resident GL limits are separate.
    result.page_limit = std::min(uint64_t(UINT32_MAX) / 4u,
        result.word_limit / kGpuPaintArchivePageWords - kGpuPaintArchivePagesPerBlock - 1u);
    const auto multiply = [](uint64_t a, uint64_t b) {
        return b && a > UINT64_MAX / b ? uint64_t(UINT64_MAX) : a * b;
    };
    const auto add = [](uint64_t a, uint64_t b) {
        return a > UINT64_MAX - b ? uint64_t(UINT64_MAX) : a + b;
    };
    result.virtual_page_capacity = add(source_pages, multiply(archive_blocks, kGpuPaintArchivePagesPerBlock));
    result.word_count = add(add(source_roots, multiply(root_records, 5u)),
        multiply(archive_blocks, kGpuPaintArchiveBlockWords));
    result.pages_fit = result.virtual_page_capacity <= result.page_limit;
    result.words_fit = result.word_count < result.word_limit;
    return result;
}
const char* gpu_paint_archive_addressing_name(GpuPaintArchiveAddressing addressing) noexcept
{
    switch (addressing) {
    case GpuPaintArchiveAddressing::FlatFragment: return "flat_fragment";
    case GpuPaintArchiveAddressing::BlockPaged: return "block_paged";
    }
    return "invalid";
}
const char* gpu_paint_archive_prepare_failure_name(GpuPaintArchivePrepareFailure failure) noexcept
{
    switch (failure) {
    case GpuPaintArchivePrepareFailure::None: return "none";
    case GpuPaintArchivePrepareFailure::Cancelled: return "cancelled";
    case GpuPaintArchivePrepareFailure::VirtualPageCapacity: return "virtual_page_capacity";
    case GpuPaintArchivePrepareFailure::FlatWordCapacity: return "flat_fragment_word_capacity";
    case GpuPaintArchivePrepareFailure::VirtualWordCapacity: return "virtual_word_capacity";
    case GpuPaintArchivePrepareFailure::HostMemory: return "host_memory";
    case GpuPaintArchivePrepareFailure::Allocation: return "allocation";
    case GpuPaintArchivePrepareFailure::InvalidArchive: return "invalid_archive";
    }
    return "invalid";
}

uint32_t GpuPaintWorkingPageArchive::page_capacity() const
{
    return static_cast<uint32_t>(blocks.size() * kGpuPaintArchivePagesPerBlock);
}

const GpuPaintArchivePage* GpuPaintWorkingPageArchive::page(uint32_t slot) const
{
    if (slot < source_page_capacity) return nullptr;
    const uint32_t local = slot - source_page_capacity;
    const uint32_t b = local / kGpuPaintArchivePagesPerBlock;
    const uint32_t p = local % kGpuPaintArchivePagesPerBlock;
    return b < blocks.size() && blocks[b] && p < blocks[b]->size() ? &(*blocks[b])[p] : nullptr;
}

bool GpuPaintWorkingPageArchive::has_page_payload() const
{
    if (host_bytes != 0u) return true;
    if (std::any_of(cold_blocks.begin(), cold_blocks.end(),
        [](const auto& block) { return block != nullptr; })) return true;
    return canonical_source && std::any_of(canonical_live_blocks.begin(), canonical_live_blocks.end(),
        [](uint8_t live) { return live != 0u; });
}

bool GpuPaintWorkingPageArchive::has_deferred_blocks() const noexcept
{
    if (std::any_of(cold_blocks.begin(), cold_blocks.end(),
        [](const auto& block) { return block != nullptr; })) return true;
    return canonical_source && std::any_of(canonical_live_blocks.begin(),
        canonical_live_blocks.end(), [](uint8_t live) { return live != 0u; });
}

bool GpuPaintWorkingPageArchive::has_block(uint32_t block) const
{
    return block < blocks.size() && (blocks[block] ||
        (block < cold_blocks.size() && cold_blocks[block]) ||
        (canonical_source && block < canonical_source->block_count() &&
         block < canonical_live_blocks.size() && canonical_live_blocks[block] != 0u));
}

std::shared_ptr<const GpuPaintWorkingPageArchive::Block> GpuPaintWorkingPageArchive::load_block(uint32_t block) const
{
    if (!has_block(block)) return {};
    if (blocks[block]) return blocks[block];
    if (block < cold_blocks.size() && cold_blocks[block]) return cold_blocks[block]->load_block();
    return canonical_source->load_block(block);
}

bool GpuPaintWorkingPageArchive::read_page(uint32_t slot, GpuPaintArchivePage& out_page) const
{
    if (slot < source_page_capacity) return false;
    // Materialized archive blocks are immutable and owned for this archive's
    // whole lifetime. Avoid a shared_ptr refcount pair for every node visited
    // while rebuilding exact root dependencies. Lazy canonical blocks still
    // take an owner below because their small source cache may evict them.
    if (const auto* materialized = page(slot)) {
        out_page = *materialized;
        return true;
    }
    const uint32_t local = slot - source_page_capacity;
    const auto owner = load_block(local / kGpuPaintArchivePagesPerBlock);
    const uint32_t offset = local % kGpuPaintArchivePagesPerBlock;
    if (!owner || offset >= owner->size()) return false;
    out_page = (*owner)[offset];
    return true;
}

uint32_t GpuPaintWorkingPageArchive::root_offset(uint32_t facet) const
{
    if (facet >= source_root_count) return invalid;
    const uint32_t page = facet / kGpuPaintArchiveRootDirectoryPageSize;
    const uint32_t offset = facet % kGpuPaintArchiveRootDirectoryPageSize;
    if (page >= root_directory.size() || !root_directory[page]) return invalid;
    const uint32_t index = (*root_directory[page])[offset];
    return index < roots.size() && roots[index].facet == facet ? index : invalid;
}

const GpuPaintArchiveRoot* GpuPaintWorkingPageArchive::root(uint32_t facet) const
{
    const uint32_t index = root_offset(facet);
    return index == invalid ? nullptr : &roots[index];
}

// Optional worker metadata only. This is not a cache admission certificate.
static void trace_reuse_layout_candidate(
    const GpuPaintWorkingPageArchive& source,
    const GpuPaintWorkingPageArchive& candidate,
    const SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive>& locality,
    const SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive>& remaining) noexcept
{
    static const bool requested = [] {
        const char* flag = std::getenv("CREALITY_GPU_PAINT_LAYOUT_PROOF_TRACE");
        return flag && std::strcmp(flag, "1") == 0;
    }();
    constexpr size_t max_roots = 1024u;
    constexpr uint64_t max_refs = 65536u;
    if (!requested || source.source_root_count > max_roots) return;
    struct RestoreRejections {
        uint64_t before = surface_paint_host_memory_thread_rejections();
        ~RestoreRejections() { surface_paint_host_memory_thread_rejections() = before; }
    } restore_rejections;
    uint64_t trace_id = 0u;
    const auto unavailable = [&](const char* reason) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_layout_proof_candidate schema=layout_proof_candidate_v1"
                << " result=unavailable trace_id=" << trace_id
                << " reason=" << reason
                << " source_id=" << reinterpret_cast<uintptr_t>(&source)
                << " source_revision=" << source.revision
                << " candidate_id=" << reinterpret_cast<uintptr_t>(&candidate)
                << " candidate_revision=" << candidate.revision
                << " admission_certificate=0 authority_mutated=0 page_payload_reads=0";
        });
    };
    try {
        if (!PaintProfiling::enabled()) return;
        static std::atomic<uint64_t> next_trace_id{1u};
        trace_id = next_trace_id.load(std::memory_order_relaxed);
        for (;;) {
            if (trace_id == UINT64_MAX) { unavailable("trace_id_exhausted"); return; }
            if (next_trace_id.compare_exchange_weak(trace_id, trace_id + 1u,
                    std::memory_order_relaxed)) break;
        }
        const auto started = PaintProfiling::timestamp_us();
        if (source.source_root_count == 0u ||
            source.source_root_count != candidate.source_root_count ||
            source.source_page_capacity != candidate.source_page_capacity ||
            candidate.roots.size() > max_roots ||
            source.roots.size() != candidate.roots.size()) {
            unavailable("root_scope_or_limit"); return;
        }
        if (!source.page_semantic_tree || !candidate.page_semantic_tree ||
            !source.page_semantic_tree->identity.valid() ||
            source.page_semantic_tree->identity.root_count != source.source_root_count ||
            source.page_semantic_tree->identity != candidate.page_semantic_tree->identity) {
            unavailable("page_identity"); return;
        }
        if (!candidate.page_visit_counts_valid ||
            candidate.block_page_visits.size() != candidate.blocks.size() ||
            candidate.block_root_references.size() != candidate.blocks.size()) {
            unavailable("visit_evidence"); return;
        }
        // Fixed metadata scratch only; do not acquire a checkpoint_base owner.
        std::array<uint64_t, max_roots> visits{};
        std::array<uint8_t, max_roots> flags{}, facets{};
        for (uint32_t index : locality) {
            if (index >= candidate.roots.size() || flags[index] != 0u) {
                unavailable("locality_manifest"); return;
            }
            flags[index] = 1u;
        }
        for (uint32_t index : remaining) {
            if (index >= candidate.roots.size() || flags[index] != 1u) {
                unavailable("remaining_manifest"); return;
            }
            flags[index] |= 2u;
        }
        uint64_t total_refs = 0u, manifest_hash = 14695981039346656037ull;
        size_t complete_root_max_blocks = 0u;
        const auto mix = [&](uint64_t value) {
            for (unsigned byte = 0u; byte < 8u; ++byte) {
                manifest_hash = (manifest_hash ^ (value & 255u)) * 1099511628211ull;
                value >>= 8u;
            }
        };
        for (size_t index = 0u; index < candidate.roots.size(); ++index) {
            const auto& root = candidate.roots[index];
            if (root.facet >= candidate.source_root_count || facets[root.facet] ||
                !root.logical_digest.valid()) {
                unavailable("root_evidence"); return;
            }
            facets[root.facet] = 1u;
            const size_t count = root.blocks ? root.blocks->size() : 0u;
            if (count > max_refs - total_refs) { unavailable("block_ref_limit"); return; }
            total_refs += count;
            complete_root_max_blocks = std::max(complete_root_max_blocks, count);
            if (mixed(root.node) && root.node[2] >= candidate.source_page_capacity && count == 0u) {
                unavailable("missing_dependency_set"); return;
            }
            uint32_t previous_block = invalid;
            if (root.blocks) for (const auto& ref : *root.blocks) {
                if (ref.block >= candidate.blocks.size() || !candidate.has_block(ref.block) ||
                    ref.page_visits == 0u || candidate.block_root_references[ref.block] == 0u ||
                    candidate.block_page_visits[ref.block] < ref.page_visits ||
                    (previous_block != invalid && ref.block <= previous_block) ||
                    ref.page_visits > UINT64_MAX - visits[index]) {
                    unavailable("block_visit_evidence"); return;
                }
                visits[index] += ref.page_visits;
                previous_block = ref.block;
            }
            mix(index); mix(root.facet); mix(count); mix(visits[index]);
            mix(candidate.root_locality_target(root)); mix(flags[index]);
            mix(root.logical_digest.version); mix(root.logical_digest.visible_hash);
            mix(root.logical_digest.structure_hash); mix(root.logical_digest.explicit_node_count);
            if (root.blocks) for (const auto& ref : *root.blocks) {
                mix(ref.block); mix(ref.page_visits);
            }
        }
        const bool base_owner_matches =
            !source.checkpoint_base.owner_before(candidate.checkpoint_base) &&
            !candidate.checkpoint_base.owner_before(source.checkpoint_base);
        const auto emit = [&](auto&& builder) {
            bool built = false;
            PaintProfiling::log_info([&](auto& log) {
                builder(log);
                built = log.good();
            });
            return built; // Sink success is unknown: the reader must verify every row.
        };
        const auto prefix = [&](auto& log, const char* result) {
            log << "phase=gpu_paint_layout_proof_candidate schema=layout_proof_candidate_v1"
                << " result=" << result << " trace_id=" << trace_id;
        };
        const auto identity = [&](auto& log, const char* name, const auto& archive) {
            const auto& value = archive.page_semantic_tree->identity;
            log << ' ' << name << "_id=" << reinterpret_cast<uintptr_t>(&archive)
                << ' ' << name << "_revision=" << archive.revision
                << ' ' << name << "_page_version=" << value.version
                << ' ' << name << "_page_roots=" << value.root_count
                << ' ' << name << "_page_default=" << value.default_state
                << ' ' << name << "_page_chunk_roots=" << value.chunk_roots
                << ' ' << name << "_page_visible=" << value.visible_hash
                << ' ' << name << "_page_structure=" << value.structure_hash
                << ' ' << name << "_page_nodes=" << value.logical_node_count;
        };
        if (!emit([&](auto& log) {
            prefix(log, "begin"); identity(log, "source", source); identity(log, "candidate", candidate);
            log << " checkpoint_predecessor_identity=unavailable"
                << " source_base_expired=" << source.checkpoint_base.expired()
                << " candidate_base_expired=" << candidate.checkpoint_base.expired()
                << " same_checkpoint_base_weak_owner=" << base_owner_matches
                << " source_facets=" << candidate.source_root_count
                << " source_page_capacity=" << candidate.source_page_capacity
                << " archive_blocks=" << candidate.blocks.size()
                << " root_records=" << candidate.roots.size() << " total_block_refs=" << total_refs
                << " locality_roots=" << locality.size() << " remaining_roots=" << remaining.size()
                << " complete_root_max_blocks=" << complete_root_max_blocks
                << " reported_root_max_blocks=" << candidate.max_root_block_references
                << " page_visit_counts_valid=" << candidate.page_visit_counts_valid
                << " original_small_root_T=" << kGpuPaintArchiveRootLocalityTarget
                << " pin_guarantee_blocks=" << kGpuPaintArchiveWorkingPinGuarantee
                << " root_limit=" << max_roots << " block_ref_limit=" << max_refs
                << " manifest_hash=" << manifest_hash << " hash_policy=fnv1a_u64_le_v1"
                << " scope=all_candidate_archive_roots_before_full_fallback"
                << " absent_facets=borrowed_source_domain_state_unobserved admission_certificate=0"
                << " authority_mutated=0 page_payload_reads=0";
        })) { unavailable("begin_not_built"); return; }
        for (size_t index = 0u; index < candidate.roots.size(); ++index) {
            const auto& root = candidate.roots[index];
            if (!emit([&](auto& log) {
                prefix(log, "root");
                log << " root_index=" << index << " facet=" << root.facet
                    << " block_count=" << (root.blocks ? root.blocks->size() : 0u)
                    << " archive_page_visits=" << visits[index] << " visits_known=1"
                    << " actual_T=" << candidate.root_locality_target(root)
                    << " locality_selected=" << ((flags[index] & 1u) != 0u)
                    << " remaining=" << ((flags[index] & 2u) != 0u)
                    << " digest_version=" << root.logical_digest.version
                    << " digest_visible=" << root.logical_digest.visible_hash
                    << " digest_structure=" << root.logical_digest.structure_hash
                    << " digest_nodes=" << root.logical_digest.explicit_node_count
                    << " block_ids=";
                if (!root.blocks || root.blocks->empty()) log << "none";
                else for (size_t n = 0u; n < root.blocks->size(); ++n) {
                    if (n) log << ',';
                    log << (*root.blocks)[n].block;
                }
                log << " block_visits=";
                if (!root.blocks || root.blocks->empty()) log << "none";
                else for (size_t n = 0u; n < root.blocks->size(); ++n) {
                    if (n) log << ',';
                    log << (*root.blocks)[n].page_visits;
                }
            })) { unavailable("root_not_built"); return; }
        }
        if (!emit([&](auto& log) {
            prefix(log, "complete");
            log << " root_records=" << candidate.roots.size() << " total_block_refs=" << total_refs
                << " manifest_hash=" << manifest_hash << " hash_policy=fnv1a_u64_le_v1"
                << " observation_elapsed_us=" << PaintProfiling::timestamp_us() - started
                << " admission_certificate=0 authority_mutated=0 page_payload_reads=0";
        })) unavailable("complete_not_built");
    } catch (...) {
        unavailable("telemetry_exception");
    }
}

GpuPaintArchiveSealedBrushLayout GpuPaintWorkingPageArchive::prepare_sealed_brush_layout(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& value,
    const GpuPaintArchivePrepareOptions& options,
    const GpuPaintArchiveSealedBrushBounds& bounds)
{
    if (value && !options.stable_page_addresses &&
        (!options.cancel || !options.cancel->load(std::memory_order_relaxed))) {
        const auto progress = value->sealed_brush_progress(bounds);
        if (progress.qualified &&
            (!options.cancel || !options.cancel->load(std::memory_order_relaxed)))
            return {value, progress};
    }
    return {repair_prefetched_layout(value, options), {}};
}

std::shared_ptr<const GpuPaintWorkingPageArchive> GpuPaintWorkingPageArchive::repair_prefetched_layout(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& value,
    const GpuPaintArchivePrepareOptions& options,
    GpuPaintArchiveSparseMaintenanceReport* sparse_report,
    GpuPaintArchivePrepareReport* out_report)
{
    GpuPaintArchivePrepareReport local_report;
    auto& diagnostic = out_report ? *out_report : local_report;
    diagnostic = {};
    diagnostic.stage = "layout_selection";
    GpuPaintArchiveSparseMaintenanceReport sparse;
    sparse.enabled = options.compact_sparse_pages;
    if (sparse_report) *sparse_report = sparse;
    try {
        if (!value) return {};
        sparse.reads = value->growth.reads;
        sparse.cold_reused_subtrees = value->growth.cold_reused_subtrees;
        sparse.cold_reuse_proof_blocks = value->growth.cold_reuse_proof_blocks;
        sparse.cold_reuse_proof_us = value->growth.cold_reuse_proof_us;
        const bool value_exclusive = value.use_count() == 1u;
        const auto raw_capacity = [](const auto& archive) {
            uint64_t bytes = 0u;
            for (const auto& block : archive->blocks)
                if (block) bytes = retained_add(bytes,
                    retained_multiply(block->capacity(), sizeof(GpuPaintArchivePage)));
            return bytes;
        };
        const auto started = PaintProfiling::timestamp_us();
        using Indices = SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive>;
        Indices locality;
        uint64_t density_skipped_roots = 0u, density_full_copy_skipped_roots = 0u;
        for (uint32_t index : value->checkpoint_changed_root_indices) {
            require(!options.cancel || !options.cancel->load(std::memory_order_relaxed));
            require(index < value->roots.size());
            const auto& root = value->roots[index];
            if (root.blocks && root.blocks->size() > value->root_locality_target(root))
                locality.push_back(index);
            else if (root.blocks && root.blocks->size() > kGpuPaintArchiveRootLocalityTarget)
                ++density_skipped_roots;
        }
        uint64_t copied_pages = 0u, fallback_roots = 0u;
        const auto pack = [&](const auto& source, const Indices& indices, bool reuse, bool bounded_sparse = false) {
            GpuPaintArchiveInput input;
            input.base_page_capacity = source->source_page_capacity + source->page_capacity();
            for (uint32_t index : indices) {
                input.facets.push_back(source->roots[index].facet);
                input.roots.push_back(source->roots[index].node);
            }
            auto repair = options;
            repair.stable_page_addresses = false;
            repair.accumulate_changed_roots = true;
            repair.compact_all_input_roots = true;
            repair.reuse_checkpoint_base_pages = reuse;
            repair.compact_sparse_pages = false; // Selection and budget are proven below.
            if (bounded_sparse) repair.max_workers = 1u; // The private quota uses producer-local accounting.
            std::vector<GpuPaintArchiveInput> inputs;
            inputs.push_back(std::move(input));
            GpuPaintArchivePrepareReport pack_report;
            auto result = prepare(source, source->source_root_count, source->source_page_capacity,
                std::move(inputs), repair, &pack_report);
            if (!result) diagnostic = pack_report;
            require(bool(result));
            require(!source->page_semantic_tree || (result->page_semantic_tree &&
                result->page_semantic_tree->identity == source->page_semantic_tree->identity));
            for (uint32_t index : indices)
                require(result->roots[index].logical_digest == source->roots[index].logical_digest);
            copied_pages += result->compacted_inherited_pages;
            merge_archive_read_report(sparse.reads, result->growth.reads);
            sparse.cold_reused_subtrees += result->growth.cold_reused_subtrees;
            sparse.cold_reuse_proof_blocks += result->growth.cold_reuse_proof_blocks;
            sparse.cold_reuse_proof_us += result->growth.cold_reuse_proof_us;
            return result;
        };
        auto packed = value;
        if (!locality.empty()) {
            packed = pack(value, locality, true);
            Indices remaining;
            for (uint32_t index : locality) {
                const auto& root = packed->roots[index];
                if (root.blocks && root.blocks->size() > packed->root_locality_target(root))
                    remaining.push_back(index);
                else if (root.blocks && root.blocks->size() > kGpuPaintArchiveRootLocalityTarget)
                    ++density_full_copy_skipped_roots;
            }
            fallback_roots = remaining.size();
            trace_reuse_layout_candidate(*value, *packed, locality, remaining);
            if (!remaining.empty()) packed = pack(packed, remaining, false);
        }

        // Bounded whole-block evacuation. A partial scan is sufficient only
        // when its owner count equals the exact archive reference count. Roots
        // outside the checkpoint manifest may participate, but never an owner
        // that has not been found. No persistent reverse index is allocated.
        sparse.source_exclusive = packed == value ? value_exclusive : packed.use_count() == 1u;
        sparse.source_capacity_bytes = raw_capacity(packed);
        sparse.result_capacity_bytes = sparse.source_capacity_bytes;
        for (const auto& block : packed->blocks)
            if (sparse.source_exclusive && block && block.use_count() == 1u)
                sparse.source_exclusive_capacity_bytes = retained_add(
                    sparse.source_exclusive_capacity_bytes,
                    retained_multiply(block->capacity(), sizeof(GpuPaintArchivePage)));
        uint64_t evacuated_blocks = 0u;
        try {
        Indices candidates;
        if (options.compact_sparse_pages && options.sparse_repack_budget_bytes &&
            packed->page_visit_counts_valid && !packed->roots.empty() &&
            packed->block_page_visits.size() == packed->blocks.size() &&
            packed->block_root_references.size() == packed->blocks.size()) {
            for (uint32_t b = 0u; b < packed->blocks.size(); ++b) {
                const auto& block = packed->blocks[b];
                if (!block || block->size() < 64u ||
                    packed->block_page_visits[b] > block->size() / 2u) continue;
                const uint64_t capacity = retained_multiply(block->capacity(), sizeof(GpuPaintArchivePage));
                ++sparse.candidate_blocks;
                sparse.candidate_capacity_bytes = retained_add(sparse.candidate_capacity_bytes, capacity);
                const uint64_t dead_pages = block->size() -
                    std::min<uint64_t>(block->size(), packed->block_page_visits[b]);
                sparse.candidate_dead_page_lower_bound += dead_pages;
                // Archive aliases do not increment the block's use_count.
                // Both ownership layers must permit retiring the old payload.
                if (!sparse.source_exclusive || block.use_count() != 1u) {
                    ++sparse.shared_blocks_skipped;
                    sparse.shared_capacity_bytes_skipped = retained_add(
                        sparse.shared_capacity_bytes_skipped, capacity);
                    sparse.shared_dead_page_lower_bound_skipped += dead_pages;
                } else candidates.push_back(b);
            }
        }
        if (!candidates.empty()) {
            SurfacePaintHostVector<Indices, SurfacePaintHostMemoryKind::Archive> owners(packed->blocks.size());
            const uint32_t scan_begin = packed->sparse_scan_cursor % static_cast<uint32_t>(packed->roots.size());
            const uint32_t scan_count = static_cast<uint32_t>(std::min<size_t>(
                packed->roots.size(), options.sparse_scan_root_limit));
            for (uint32_t n = 0u; n < scan_count; ++n) {
                require(!options.cancel || !options.cancel->load(std::memory_order_relaxed));
                const uint32_t index = static_cast<uint32_t>((uint64_t(scan_begin) + n) % packed->roots.size());
                const auto& root = packed->roots[index];
                const uint64_t refs = root.blocks ? root.blocks->size() : 0u;
                if (refs > options.sparse_scan_reference_limit - sparse.scanned_references) break;
                sparse.scanned_references += refs; ++sparse.scanned_roots;
                if (!root.blocks) continue;
                for (uint32_t b : *root.blocks) {
                    require(b < owners.size());
                    const auto& block = packed->blocks[b];
                    if (!block || block->size() < 64u ||
                        packed->block_page_visits[b] > block->size() / 2u ||
                        block.use_count() != 1u) continue;
                    owners[b].push_back(index);
                }
            }
            // A bitset bounds dedup scratch independently of the number of
            // root references. Page visits are a conservative copy upper bound
            // even if multiple roots alias the same immutable page.
            SurfacePaintHostVector<uint64_t, SurfacePaintHostMemoryKind::Archive> marked(
                (packed->roots.size() + 63u) / 64u, 0u);
            Indices selected, blocks;
            for (uint32_t b : candidates) {
                if (owners[b].size() != packed->block_root_references[b]) {
                    ++sparse.incomplete_owner_blocks;
                    continue;
                }
                uint64_t cost = 0u;
                bool materialized_dependencies = true;
                for (uint32_t index : owners[b]) {
                    if (marked[index / 64u] & (uint64_t{1} << (index % 64u))) continue;
                    for (const auto& ref : *packed->roots[index].blocks) {
                        require(ref.page_visits != 0u && ref.block < packed->blocks.size());
                        materialized_dependencies = materialized_dependencies && packed->blocks[ref.block] != nullptr;
                        cost = retained_add(cost, uint64_t(ref.page_visits) * sizeof(GpuPaintArchivePage));
                    }
                }
                // Loading lazy blocks could mutate a shared source cache and
                // release allocations outside this producer's private quota.
                if (!materialized_dependencies) {
                    ++sparse.lazy_dependency_blocks_skipped;
                    continue;
                }
                if (cost > options.sparse_repack_budget_bytes - sparse.admitted_copy_bytes) {
                    ++sparse.copy_budget_blocks_skipped;
                    continue;
                }
                sparse.admitted_copy_bytes += cost; blocks.push_back(b);
                for (uint32_t index : owners[b]) {
                    auto& word = marked[index / 64u];
                    const uint64_t bit = uint64_t{1} << (index % 64u);
                    if (word & bit) continue;
                    word |= bit; selected.push_back(index);
                }
            }
            sparse.selected_roots = selected.size(); sparse.selected_blocks = blocks.size();
            if (!selected.empty()) {
                std::sort(selected.begin(), selected.end());
                auto candidate = [&] {
                    SurfacePaintHostMemoryScope quota(options.sparse_repack_budget_bytes);
                    try {
                        auto result = pack(packed, selected, false, true);
                        require(quota.valid);
                        sparse.new_retained_host_bytes = quota.used_bytes;
                        sparse.prepare_peak_host_bytes = quota.peak_bytes;
                        quota.close(); // Close before any older owner can be replaced.
                        return result;
                    } catch (...) {
                        sparse.new_retained_host_bytes = quota.used_bytes;
                        sparse.prepare_peak_host_bytes = quota.peak_bytes;
                        throw;
                    }
                }();
                require(candidate->compacted_inherited_pages <= sparse.admitted_copy_bytes / sizeof(GpuPaintArchivePage));
                for (uint32_t b : blocks) {
                    require(!candidate->has_block(b));
                    ++evacuated_blocks;
                }
                uint64_t retired_capacity = 0u, new_capacity = 0u;
                for (size_t b = 0u; b < packed->blocks.size(); ++b) {
                    const auto& block = packed->blocks[b];
                    if (block && block.use_count() == 1u &&
                        (b >= candidate->blocks.size() || candidate->blocks[b] != block))
                        retired_capacity = retained_add(retired_capacity,
                            retained_multiply(block->capacity(), sizeof(GpuPaintArchivePage)));
                }
                for (size_t b = 0u; b < candidate->blocks.size(); ++b) {
                    const auto& block = candidate->blocks[b];
                    if (block && (b >= packed->blocks.size() || packed->blocks[b] != block))
                        new_capacity = retained_add(new_capacity,
                            retained_multiply(block->capacity(), sizeof(GpuPaintArchivePage)));
                }
                sparse.new_capacity_bytes = new_capacity;
                // New metadata is charged in full. Credit only directly owned
                // vector capacity when this entire source archive can retire;
                // shared root/page blocks and semantic evidence are excluded.
                require(sparse.new_retained_host_bytes >= new_capacity);
                sparse.metadata_growth_upper_bytes = sparse.new_retained_host_bytes - new_capacity;
                sparse.retired_exclusive_metadata_lower_bytes = sparse.source_exclusive ?
                    archive_intrinsic_metadata_bytes(*packed) : 0u;
                // This future retirement is a net-benefit test only. The quota
                // above still admitted the complete old/new allocation overlap.
                if (retained_add(retired_capacity,
                        sparse.retired_exclusive_metadata_lower_bytes) >
                        sparse.new_retained_host_bytes &&
                    raw_capacity(candidate) < sparse.source_capacity_bytes) {
                    sparse.retired_exclusive_capacity_bytes = retired_capacity;
                    sparse.applied = true;
                    packed = std::move(candidate);
                } else {
                    sparse.capacity_rejected = true;
                    evacuated_blocks = 0u;
                }
            }
        }
        } catch (...) {
            sparse.rejected = true;
            if (options.cancel && options.cancel->load(std::memory_order_relaxed)) {
                diagnostic.failure = GpuPaintArchivePrepareFailure::Cancelled;
                diagnostic.stage = "layout_sparse_maintenance";
                if (sparse_report) *sparse_report = sparse;
                return {};
            }
            // Optional maintenance cannot throw away a successful mandatory
            // locality repair or force another GPU readback under host pressure.
            evacuated_blocks = 0u;
        }
        sparse.result_capacity_bytes = raw_capacity(packed);
        if (sparse_report) *sparse_report = sparse;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_archive_layout_repair result=" << (packed == value ? "kept_original" : "prepared")
                << " archive_id=" << reinterpret_cast<uintptr_t>(packed.get())
                << " archive_revision=" << packed->revision << " source_revision=" << value->revision
                << " repaired_roots=" << locality.size() + (sparse.applied ? sparse.selected_roots : 0u)
                << " copied_pages=" << copied_pages
                << " locality_roots=" << locality.size() << " full_root_fallbacks=" << fallback_roots
                << " locality_policy=density_bounded_v1"
                << " density_skipped_roots=" << density_skipped_roots
                << " density_full_copy_skipped_roots=" << density_full_copy_skipped_roots
                << " locality_hard_limit_blocks=" << kGpuPaintArchiveWorkingPinGuarantee
                << " scanned_roots=" << sparse.scanned_roots << " scanned_refs=" << sparse.scanned_references
                << " selected_blocks=" << sparse.selected_blocks << " evacuated_blocks=" << evacuated_blocks
                << " sparse_enabled=" << sparse.enabled << " sparse_source_exclusive=" << sparse.source_exclusive
                << " sparse_applied=" << sparse.applied << " sparse_rejected=" << sparse.rejected
                << " sparse_candidate_blocks=" << sparse.candidate_blocks
                << " sparse_candidate_capacity_bytes=" << sparse.candidate_capacity_bytes
                << " sparse_shared_blocks_skipped=" << sparse.shared_blocks_skipped
                << " sparse_shared_capacity_bytes_skipped=" << sparse.shared_capacity_bytes_skipped
                << " sparse_candidate_dead_page_lower_bound=" << sparse.candidate_dead_page_lower_bound
                << " sparse_shared_dead_page_lower_bound_skipped=" << sparse.shared_dead_page_lower_bound_skipped
                << " sparse_incomplete_owner_blocks=" << sparse.incomplete_owner_blocks
                << " sparse_lazy_dependency_blocks_skipped=" << sparse.lazy_dependency_blocks_skipped
                << " sparse_copy_budget_blocks_skipped=" << sparse.copy_budget_blocks_skipped
                << " sparse_repack_admitted_bytes=" << sparse.admitted_copy_bytes
                << " sparse_source_capacity_bytes=" << sparse.source_capacity_bytes
                << " sparse_source_exclusive_capacity_bytes=" << sparse.source_exclusive_capacity_bytes
                << " sparse_result_capacity_bytes=" << sparse.result_capacity_bytes
                << " sparse_retired_exclusive_capacity_bytes=" << sparse.retired_exclusive_capacity_bytes
                << " sparse_retired_exclusive_metadata_lower_bytes=" << sparse.retired_exclusive_metadata_lower_bytes
                << " sparse_new_capacity_bytes=" << sparse.new_capacity_bytes
                << " sparse_metadata_growth_upper_bytes=" << sparse.metadata_growth_upper_bytes
                << " sparse_new_retained_host_bytes=" << sparse.new_retained_host_bytes
                << " sparse_prepare_peak_host_bytes=" << sparse.prepare_peak_host_bytes
                << " sparse_prepare_untracked_input_descriptor_bytes=" << sizeof(GpuPaintArchiveInput)
                << " sparse_prepare_peak_scope=pack_allocator_charges"
                << " sparse_capacity_rejected=" << sparse.capacity_rejected
                << " sparse_raw_reclaim_requires_source_retirement=1"
                << " sparse_metadata_retirement_not_peak_credit=1"
                << " previous_payload_bytes=" << value->host_bytes
                << " payload_bytes=" << packed->host_bytes
                << " retired_bytes=" << packed->growth.retired_payload_bytes
                << " max_root_blocks=" << packed->max_root_block_references
                << " cold_reused_subtrees=" << sparse.cold_reused_subtrees
                << " cold_reuse_proof_blocks=" << sparse.cold_reuse_proof_blocks
                << " cold_reuse_proof_us=" << sparse.cold_reuse_proof_us
                << " sparse_repacked_roots=" << packed->growth.sparse_repacked_roots
                << " worker_us=" << PaintProfiling::timestamp_us() - started
                << " gpu_readback_bytes=0 semantic_preserved=1";
            log_archive_read_report(log, sparse.reads);
        });
        diagnostic = {};
        diagnostic.stage = "complete";
        return packed;
    } catch (const SurfacePaintHostMemoryScopeExceeded& error) {
        diagnostic.failure = GpuPaintArchivePrepareFailure::HostMemory;
        diagnostic.memory_rejection = error.rejection;
    } catch (const SurfacePaintHostMemoryExceeded& error) {
        diagnostic.failure = GpuPaintArchivePrepareFailure::HostMemory;
        diagnostic.memory_rejection = error.rejection;
    } catch (const std::bad_alloc&) {
        diagnostic.failure = GpuPaintArchivePrepareFailure::Allocation;
    } catch (...) {
        if (diagnostic.failure == GpuPaintArchivePrepareFailure::None)
            diagnostic.failure = options.cancel && options.cancel->load(std::memory_order_relaxed) ?
                GpuPaintArchivePrepareFailure::Cancelled : GpuPaintArchivePrepareFailure::InvalidArchive;
    }
    sparse.rejected = true;
    if (sparse_report) *sparse_report = sparse;
    return {};
}

std::shared_ptr<const GpuPaintWorkingPageArchive> GpuPaintWorkingPageArchive::prepare(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& previous,
    uint32_t source_roots, uint32_t source_pages, std::vector<GpuPaintArchiveInput> inputs,
    const GpuPaintArchivePrepareOptions& options,
    GpuPaintArchivePrepareReport* out_report)
{
    // Disjoint body wall times include joined parallel work, but exclude
    // logging, return cleanup and asynchronous owner delivery.
    const bool profile_timing = PaintProfiling::enabled();
    const auto profile_now = [&] { return profile_timing ? PaintProfiling::timestamp_us() : uint64_t(0u); };
    const uint64_t prepare_started_us = profile_now();
    GpuPaintArchivePrepareReport local_report;
    auto& diagnostic = out_report ? *out_report : local_report;
    diagnostic = {};
    diagnostic.plan.addressing = options.addressing;
    struct CapacityExceeded { GpuPaintArchivePrepareFailure failure; };
    struct PreparationCancelled {};
    const auto check_capacity = [&](const char* stage, uint64_t roots, uint64_t blocks) {
        diagnostic.root_count = roots; diagnostic.block_count = blocks;
        diagnostic.plan = gpu_paint_archive_address_capacity_plan(
            source_roots, roots, source_pages, blocks, options.addressing);
        if (!diagnostic.plan.pages_fit || !diagnostic.plan.words_fit) diagnostic.stage = stage;
        if (!diagnostic.plan.pages_fit)
            throw CapacityExceeded{GpuPaintArchivePrepareFailure::VirtualPageCapacity};
        if (!diagnostic.plan.words_fit)
            throw CapacityExceeded{options.addressing == GpuPaintArchiveAddressing::FlatFragment ?
                GpuPaintArchivePrepareFailure::FlatWordCapacity : GpuPaintArchivePrepareFailure::VirtualWordCapacity};
    };
    const auto log_rejection = [&]() noexcept {
        try { PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_archive_prepare result=rejected"
                << " reason=" << gpu_paint_archive_prepare_failure_name(diagnostic.failure)
                << " stage=" << diagnostic.stage
                << " memory_domain=" << surface_paint_host_memory_rejection_name(diagnostic.memory_rejection.kind)
                << " memory_snapshot_valid=" << diagnostic.memory_rejection.snapshot_valid
                << " memory_used_bytes=" << diagnostic.memory_rejection.used_bytes
                << " memory_limit_bytes=" << diagnostic.memory_rejection.limit_bytes
                << " memory_requested_bytes=" << diagnostic.memory_rejection.requested_bytes
                << " addressing=" << gpu_paint_archive_addressing_name(diagnostic.plan.addressing)
                << " virtual_page_capacity=" << diagnostic.plan.virtual_page_capacity
                << " page_limit=" << diagnostic.plan.page_limit
                << " word_count=" << diagnostic.plan.word_count
                << " word_limit=" << diagnostic.plan.word_limit
                << " root_count=" << diagnostic.root_count << " block_count=" << diagnostic.block_count
                << " previous_preserved=1 budget_override=0"
                << " digest_initial_workers=" << diagnostic.digest_initial_workers
                << " digest_successful_workers=" << diagnostic.digest_successful_workers
                << " digest_retry_count=" << diagnostic.digest_retry_count
                << " digest_failed_attempts=" << diagnostic.digest_failed_attempts
                << " digest_failed_reason=" << diagnostic.digest_failed_reason
                << " digest_failed_page_visits=" << diagnostic.digest_failed_page_visits
                << " digest_failed_fold_candidates=" << diagnostic.digest_failed_fold_candidates
                << " digest_failed_host_rejections=" << diagnostic.digest_failed_host_rejections
                << " digest_failed_wall_us=" << diagnostic.digest_failed_wall_us
                << " digest_failed_read_memory_denied_blocks=" << diagnostic.digest_failed_read_memory_denied_blocks
                << " digest_failed_read_allocation_failed_blocks=" << diagnostic.digest_failed_read_allocation_failed_blocks;
            log_archive_read_report(log, diagnostic.digest_failed_reads,
                "failed_dependency_attempts_v2", "digest_failed_reader_");
        }); } catch (...) {}
    };
    bool shared_remap_attempt = false, input_replayable = true;
    const uint64_t prepare_rejections_before = surface_paint_host_memory_thread_rejections();
    try {
        const auto check_cancelled = [&] {
            // This lambda also runs in disjoint worker ranges. Do not mutate
            // the caller-owned scalar report until those workers have joined.
            if (options.cancel && options.cancel->load(std::memory_order_relaxed))
                throw PreparationCancelled{};
        };
        check_cancelled();
        check_capacity("previous_address_domain", previous ? previous->roots.size() : 0u,
            previous ? previous->blocks.size() : 0u);
        require(source_roots != 0u && (!previous ||
            (previous->source_root_count == source_roots && previous->source_page_capacity == source_pages)));
        diagnostic.stage = "clone_metadata";
        auto next = archive_prepare_clone(previous, options.accumulate_changed_roots);
        const size_t inherited_root_count = previous ? previous->roots.size() : 0u;
        next->source_root_count = source_roots;
        next->source_page_capacity = source_pages;
        const size_t root_directory_pages =
            source_roots / kGpuPaintArchiveRootDirectoryPageSize +
            (source_roots % kGpuPaintArchiveRootDirectoryPageSize != 0u);
        if (!previous) next->root_directory.resize(root_directory_pages);
        require(next->root_directory.size() == root_directory_pages);
        ++next->revision;
        next->compacted_inherited_pages = 0u;
        next->growth = {};
        next->growth.previous_payload_bytes = previous ? previous->host_bytes : 0u;
        if (previous && !options.compact_all_input_roots && !previous->roots.empty())
            next->sparse_scan_cursor = static_cast<uint32_t>(
                (uint64_t(previous->sparse_scan_cursor) + options.sparse_scan_root_limit) % previous->roots.size());
        next->page_visit_counts_valid = !previous ||
            (previous->page_visit_counts_valid &&
             previous->block_page_visits.size() == previous->blocks.size());
        next->checkpoint_base = options.accumulate_changed_roots && previous ?
            previous->checkpoint_base : std::weak_ptr<const GpuPaintWorkingPageArchive>(previous);
        next->appended_page_count = options.accumulate_changed_roots && previous ?
            previous->appended_page_count : 0u;
        const uint32_t workers = std::max(1u, std::min(
            std::min(options.max_workers, 8u),
            std::max(1u, std::thread::hardware_concurrency() / 2u)));
        next->prepare_worker_count = 1u;
        // Admission excludes active producer scopes. Keep this owner on the
        // same scope-free caller and reset only after every borrowing reader joins.
        std::shared_ptr<GpuPaintArchivePrepareReadCache> shared_reads;
        size_t input_root_hint = 0u;
        for (const auto& input : inputs) {
            if (input.roots.size() >= 2048u - input_root_hint) {
                input_root_hint = 2048u; break;
            }
            input_root_hint += input.roots.size();
        }
        if (workers > 1u && input_root_hint > 1u && input_root_hint < 2048u &&
            previous && previous->has_deferred_blocks() && !options.stable_page_addresses)
            shared_reads = GpuPaintArchivePrepareReadCache::try_create(*previous);
        shared_remap_attempt = bool(shared_reads);
        const uint64_t shared_read_bytes = shared_reads ? shared_reads->retained_bytes() : 0u;
        uint64_t histogram_root_count = 0u;
        for (uint32_t count : next->root_block_reference_histogram)
            histogram_root_count += count;
        require(histogram_root_count == inherited_root_count);
        require(next->root_block_reference_histogram.empty() ?
            next->max_root_block_references == 0u :
            next->max_root_block_references <
                next->root_block_reference_histogram.size() &&
            next->root_block_reference_histogram[
                next->max_root_block_references] != 0u);
        GpuPaintPageSemanticChunkTreeBuilder semantic_builder;
        const bool semantic_enabled = previous != nullptr &&
            previous->page_semantic_tree != nullptr;
        if (semantic_enabled)
            require(semantic_builder.begin_from(previous->page_semantic_tree));
        const uint64_t clone_init_finished_us = profile_now();
        check_cancelled(); // Admission may have taken time; no worker owns the arena yet.
#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
        if (shared_reads)
            gpu_paint_archive_digest_test_point({GpuPaintArchiveDigestTestPoint::SharedRemapAllocation,
                0u, UINT32_MAX, workers, SIZE_MAX, 0u, 0u, GpuPaintArchiveDigestTestFailure::None});
#endif
        diagnostic.stage = "remap_tables";
        SurfacePaintHostVector<SurfacePaintHostVector<uint32_t>> remaps(inputs.size());
        SurfacePaintHostVector<SurfacePaintHostVector<uint8_t>> visiting(inputs.size());
        for (size_t i = 0; i < inputs.size(); ++i) {
            next->growth.input_pages += inputs[i].pages.size();
            require(inputs[i].facets.size() == inputs[i].roots.size());
            require(inputs[i].base_page_capacity >= source_pages);
            if (previous) require(inputs[i].base_page_capacity >=
                (options.stable_page_addresses && previous->stable_page_end != 0u ?
                    previous->stable_page_end :
                    uint64_t(source_pages) + previous->page_capacity()));
            require(static_cast<uint64_t>(inputs[i].base_page_capacity) + inputs[i].pages.size() <= invalid);
            if (!options.stable_page_addresses) {
                remaps[i].assign(inputs[i].pages.size(), invalid);
                visiting[i].assign(inputs[i].pages.size(), 0);
            }
            if (i != 0) require(inputs[i].base_page_capacity >=
                static_cast<uint64_t>(inputs[i - 1].base_page_capacity) + inputs[i - 1].pages.size());
        }
        diagnostic.stage = "remap_pages";
        if (options.stable_page_addresses) {
            // No DFS relocation/remap table. Only a partly filled final block
            // can overlap a prior chunk; COW preserves its immutable owner.
            for (const auto& input : inputs) {
                const uint64_t end = uint64_t(input.base_page_capacity) + input.pages.size();
                const uint64_t block_count = (end - source_pages + kGpuPaintArchivePagesPerBlock - 1u) /
                    kGpuPaintArchivePagesPerBlock;
                check_capacity("stable_page_range", next->roots.size(),
                    std::max<uint64_t>(next->blocks.size(), block_count));
                if (options.addressing == GpuPaintArchiveAddressing::FlatFragment)
                    require(end + kGpuPaintArchivePagesPerBlock <
                        uint64_t(std::numeric_limits<int32_t>::max()) / kGpuPaintArchivePageWords);
                next->stable_page_end = static_cast<uint32_t>(end);
                if (input.pages.empty()) continue;
                const uint32_t first = (input.base_page_capacity - source_pages) / kGpuPaintArchivePagesPerBlock;
                const uint32_t last = static_cast<uint32_t>((end - 1u - source_pages) / kGpuPaintArchivePagesPerBlock);
                for (uint32_t b = first; b <= last && b < next->blocks.size(); ++b)
                    if (next->blocks[b]) next->growth.stable_cloned_pages += next->blocks[b]->size();
                    else if (b < next->cold_blocks.size() && next->cold_blocks[b])
                        next->growth.stable_cloned_pages += next->cold_blocks[b]->page_count();
                next->growth.copied_input_pages += input.pages.size();
                next->prepare_worker_count = std::max(next->prepare_worker_count,
                    std::min(workers, last - first + 1u));
                next->blocks.resize(std::max(next->blocks.size(), size_t(last) + 1u));
                if (!next->cold_blocks.empty()) next->cold_blocks.resize(next->blocks.size());
                archive_parallel_ranges(size_t(last) - first + 1u, workers,
                    [&](size_t begin, size_t finish) {
                        for (size_t b = first + begin; b < first + finish; ++b) {
                            check_cancelled();
                            const uint64_t base = source_pages + uint64_t(b) * kGpuPaintArchivePagesPerBlock;
                            const uint64_t low = std::max<uint64_t>(base, input.base_page_capacity);
                            const uint64_t high = std::min<uint64_t>(base + kGpuPaintArchivePagesPerBlock, end);
                            auto block = archive_shared<Block>();
                            const bool has_old = next->has_block(static_cast<uint32_t>(b));
                            auto old = next->load_block(static_cast<uint32_t>(b));
                            if (!old && b < next->cold_blocks.size() && next->cold_blocks[b]) {
                                auto fallback = archive_shared<Block>();
                                require(next->cold_blocks[b]->read_block(*fallback));
                                old = std::move(fallback);
                            }
                            require(!has_old || old != nullptr);
                            block->resize(std::max(old ? old->size() : size_t(0), size_t(high - base)));
                            if (old) std::copy(old->begin(), old->end(), block->begin());
                            std::copy(input.pages.begin() + size_t(low - input.base_page_capacity),
                                input.pages.begin() + size_t(high - input.base_page_capacity),
                                block->begin() + size_t(low - base));
                            next->blocks[b] = std::move(block);
                            if (b < next->cold_blocks.size()) next->cold_blocks[b].reset();
                        }
                    });
                next->appended_page_count += input.pages.size();
            }
        } else {
            next->stable_page_end = 0u;
        }
        SurfacePaintHostVector<std::shared_ptr<Block>, SurfacePaintHostMemoryKind::Archive> added;
        SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive> added_ids, reusable_ids;
        for (uint32_t b = 0; b < next->blocks.size(); ++b)
            if (!next->has_block(b)) reusable_ids.push_back(b);
        uint32_t remap_visits = 0u;
        using InheritedRemapEntry = std::pair<const uint32_t, uint32_t>;
        std::unordered_map<uint32_t, uint32_t, std::hash<uint32_t>, std::equal_to<uint32_t>,
            SurfacePaintHostAllocator<InheritedRemapEntry, SurfacePaintHostMemoryKind::Archive>> inherited_remaps;
        bool compact_inherited_root = false;
        const auto layout_base = options.reuse_checkpoint_base_pages && previous ?
            previous->checkpoint_base.lock() : nullptr;
        const bool layout_domain_shared = layout_base && previous &&
            layout_base->source_page_capacity == source_pages &&
            layout_base->source_root_count == source_roots &&
            previous->source_page_capacity == next->source_page_capacity;
        const bool previous_has_cold = previous && std::any_of(
            previous->cold_blocks.begin(), previous->cold_blocks.end(),
            [](const auto& block) { return block != nullptr; });
        std::optional<GpuPaintArchiveReadCursor> remap_reader;
        if (!options.stable_page_addresses && previous && previous->has_deferred_blocks()) {
            remap_reader.emplace(*previous, GpuPaintArchiveReadCursor::select_cache_blocks(
                GpuPaintArchiveReadCursor::compact_cached_blocks), shared_reads.get());
            remap_reader->enable_cold_read_diagnostics();
        }
        const auto read_previous = [&](uint32_t slot, GpuPaintArchivePage& page) {
            const bool read = previous && (remap_reader ? remap_reader->read_page(slot, page) :
                previous->read_page(slot, page));
            if (!read && remap_reader) remap_reader->rethrow_read_allocation_failure();
            return read;
        };
        const auto remap = [&](auto&& self, GpuPaintArchiveNode& n,
                               size_t input_end, uint32_t depth,
                               const GpuPaintArchiveNode* shared_base_node) -> void {
            if ((remap_visits++ & 4095u) == 0u) check_cancelled();
            validate_node(n);
            require(depth <= 30u);
            if (!mixed(n) || n[2] < source_pages) return;
            const auto split = gpu_paint_sparse_subdivision(n[1]);
            const auto arity = surface_paint_subdivision_child_count(split);
            // Input coordinates can overlap newly assigned archive addresses;
            // resolve against the ORIGINAL inputs before consulting next.
            size_t owner = input_end;
            for (size_t j = 0; j < input_end; ++j)
                if (n[2] >= inputs[j].base_page_capacity &&
                    n[2] - inputs[j].base_page_capacity < inputs[j].pages.size()) { owner = j; break; }
            if (owner == input_end) {
                GpuPaintArchivePage old;
                require(read_previous(n[2], old) &&
                    old[17] == n[3] && (old[18] & 7u) == 3u && old[19] == 0u && gpu_paint_archive_padding_valid(old, split));
                if (compact_inherited_root) {
                    const uint32_t old_block = (n[2] - source_pages) / kGpuPaintArchivePagesPerBlock;
                    if (layout_domain_shared && old_block < layout_base->blocks.size() &&
                        old_block < previous->blocks.size() && previous->blocks[old_block] &&
                        previous->blocks[old_block] == layout_base->blocks[old_block])
                        return; // Immutable old subtree cannot reference the new window.
                    // Complete root dependencies were proved shared before
                    // descent. Exact path/node equality identifies its valid
                    // subtree rather than a dead page in the same cold block.
                    if (shared_base_node && n == *shared_base_node &&
                        old_block < previous->cold_blocks.size() &&
                        previous->cold_blocks[old_block]) {
                        ++next->growth.cold_reused_subtrees;
                        return;
                    }
                    const uint32_t old_address = n[2];
                    const auto found = inherited_remaps.find(old_address);
                    if (found != inherited_remaps.end()) {
                        require(found->second != invalid); // Cycle in the old graph.
                        n[2] = found->second; n[3] = 1u;
                        return;
                    }
                    inherited_remaps.emplace(old_address, invalid);
                    if (added.empty() || added.back()->size() == kGpuPaintArchivePagesPerBlock) {
                        added.emplace_back(archive_shared<Block>());
                        if (reusable_ids.empty()) {
                            check_capacity("append_page_block", next->roots.size(), uint64_t(next->blocks.size()) + 1u);
                            added_ids.push_back(static_cast<uint32_t>(next->blocks.size()));
                            next->blocks.emplace_back(added.back());
                            next->cold_blocks.resize(next->blocks.size());
                        } else {
                            added_ids.push_back(reusable_ids.back()); reusable_ids.pop_back();
                            next->blocks[added_ids.back()] = added.back();
                            if (added_ids.back() < next->cold_blocks.size())
                                next->cold_blocks[added_ids.back()].reset();
                        }
                    }
                    auto block = added.back();
                    const uint32_t index = static_cast<uint32_t>(block->size());
                    const uint64_t address = source_pages + uint64_t(added_ids.back()) * kGpuPaintArchivePagesPerBlock + index;
                    if (options.addressing == GpuPaintArchiveAddressing::FlatFragment)
                        require(address + kGpuPaintArchivePagesPerBlock <
                            uint64_t(std::numeric_limits<int32_t>::max()) / kGpuPaintArchivePageWords);
                    else require(address < diagnostic.plan.page_limit);
                    append_empty_page(*block);
                    GpuPaintArchivePage packed = old;
                    GpuPaintArchivePage base_page{};
                    const bool base_children = shared_base_node && gpu_paint_sparse_logical_tag((*shared_base_node)[1]) == gpu_paint_sparse_mixed_tag(split);
                    if (base_children)
                        require(read_previous((*shared_base_node)[2], base_page) &&
                            base_page[17] == (*shared_base_node)[3] &&
                            (base_page[18] & 7u) == 3u && base_page[19] == 0u);
                    for (uint32_t c = 0u; c < arity; ++c) {
                        auto value = child(old, c);
                        const auto base_child = base_children ? child(base_page, c) : GpuPaintArchiveNode{};
                        self(self, value, input_end, depth + 1u,
                            base_children ? &base_child : nullptr);
                        std::copy(value.begin(), value.end(), packed.begin() + c * 4u);
                    }
                    packed[16] = invalid; packed[17] = 1u; packed[18] = 3u;
                    (*block)[index] = packed;
                    inherited_remaps[old_address] = static_cast<uint32_t>(address);
                    n[2] = static_cast<uint32_t>(address); n[3] = 1u;
                    ++next->compacted_inherited_pages;
                    ++next->appended_page_count;
                }
                return;
            }
            const uint32_t old_index = n[2] - inputs[owner].base_page_capacity;
            const auto& old = inputs[owner].pages[old_index];
            require(old[17] == n[3] && (old[18] & 7u) == 3u && old[19] == 0u && gpu_paint_archive_padding_valid(old, split));
            require(visiting[owner][old_index] != 1u);
            if (remaps[owner][old_index] == invalid) {
                visiting[owner][old_index] = 1u;
                if (added.empty() || added.back()->size() == kGpuPaintArchivePagesPerBlock) {
                    added.emplace_back(archive_shared<Block>());
                    if (reusable_ids.empty()) {
                        check_capacity("append_page_block", next->roots.size(), uint64_t(next->blocks.size()) + 1u);
                        added_ids.push_back(static_cast<uint32_t>(next->blocks.size()));
                        next->blocks.emplace_back(added.back());
                        next->cold_blocks.resize(next->blocks.size());
                    } else {
                        added_ids.push_back(reusable_ids.back());
                        reusable_ids.pop_back();
                        next->blocks[added_ids.back()] = added.back();
                        if (added_ids.back() < next->cold_blocks.size())
                            next->cold_blocks[added_ids.back()].reset();
                    }
                }
                auto block = added.back();
                const uint32_t page_index = static_cast<uint32_t>(block->size());
                const uint64_t address = source_pages +
                    uint64_t(added_ids.back()) * kGpuPaintArchivePagesPerBlock + page_index;
                // Flat images form signed virtual words. Paged parents must
                // resolve their virtual block before resident texel arithmetic.
                if (options.addressing == GpuPaintArchiveAddressing::FlatFragment)
                    require(address + kGpuPaintArchivePagesPerBlock <
                        uint64_t(std::numeric_limits<int32_t>::max()) / kGpuPaintArchivePageWords);
                else require(address < diagnostic.plan.page_limit);
                remaps[owner][old_index] = static_cast<uint32_t>(address);
                append_empty_page(*block);
                ++next->growth.copied_input_pages;
                GpuPaintArchivePage packed = old;
                GpuPaintArchivePage base_page{};
                const bool base_children = shared_base_node && gpu_paint_sparse_logical_tag((*shared_base_node)[1]) == gpu_paint_sparse_mixed_tag(split);
                if (base_children)
                    require(read_previous((*shared_base_node)[2], base_page) &&
                        base_page[17] == (*shared_base_node)[3] &&
                        (base_page[18] & 7u) == 3u && base_page[19] == 0u);
                for (uint32_t c = 0; c < arity; ++c) {
                    auto value = child(old, c);
                    const auto base_child = base_children ? child(base_page, c) : GpuPaintArchiveNode{};
                    self(self, value, owner + 1u, depth + 1u,
                        base_children ? &base_child : nullptr);
                    std::copy(value.begin(), value.end(), packed.begin() + c * 4u);
                }
                packed[16] = invalid; packed[17] = 1u; packed[18] = 3u;
                (*block)[page_index] = packed;
                visiting[owner][old_index] = 2u;
                ++next->appended_page_count;
            }
            n[2] = remaps[owner][old_index]; n[3] = 1u;
        };
        // Sparse drag checkpoints keep hash-based admission, while dense height
        // checkpoints use two compact bitsets plus a linear changed-root list.
        // At 8.4M facets the bitsets retain about 2 MiB total instead of two
        // multi-hundred-megabyte unordered_set node tables.
        size_t potential_changed_roots = 0u;
        for (const auto& input : inputs) {
            if (potential_changed_roots < source_roots)
                potential_changed_roots += std::min(
                    input.roots.size(),
                    size_t(source_roots) - potential_changed_roots);
        }
        require(next->roots.size() <= source_roots);
        const size_t remaining_root_capacity =
            size_t(source_roots) - next->roots.size();
        // Avoid geometric vector growth retaining almost a second dense root
        // table while a first height stroke installs millions of roots.
        next->roots.reserve(next->roots.size() + std::min(
            potential_changed_roots, remaining_root_capacity));
        constexpr size_t dense_root_threshold = 64u * 1024u;
        const bool dense_root_batch =
            potential_changed_roots >= dense_root_threshold;
        const size_t root_mark_words =
            (size_t(source_roots) + 63u) / 64u;
        SurfacePaintHostVector<uint64_t> input_root_marks;
        SurfacePaintHostVector<uint64_t> changed_root_marks;
        SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive> changed;
        using RootSet = std::unordered_set<uint32_t, std::hash<uint32_t>, std::equal_to<uint32_t>,
            SurfacePaintHostAllocator<uint32_t, SurfacePaintHostMemoryKind::Archive>>;
        RootSet sparse_changed;
        if (dense_root_batch) {
            input_root_marks.resize(root_mark_words, 0u);
            changed_root_marks.resize(root_mark_words, 0u);
        } else {
            sparse_changed.reserve(potential_changed_roots);
        }
        changed.reserve(potential_changed_roots);
        const auto mark_root_once = [](auto& marks, uint32_t root) {
            auto& word = marks[root / 64u];
            const uint64_t bit = uint64_t(1u) << (root % 64u);
            const bool first = (word & bit) == 0u;
            word |= bit;
            return first;
        };
        // Only pages receiving a NEW facet index become writable. Existing
        // roots never change directory entries, and all untouched pages remain
        // shared with the previous immutable checkpoint.
        SurfacePaintHostVector<
            std::shared_ptr<GpuPaintArchiveRootDirectoryPage>>
            directory_writes(next->root_directory.size());
        const auto add_root_index = [&](uint32_t facet, uint32_t index) {
            const uint32_t page_id =
                facet / kGpuPaintArchiveRootDirectoryPageSize;
            const uint32_t page_offset =
                facet % kGpuPaintArchiveRootDirectoryPageSize;
            auto& writable_page = directory_writes[page_id];
            if (!writable_page) {
                writable_page =
                    archive_shared<GpuPaintArchiveRootDirectoryPage>();
                if (next->root_directory[page_id])
                    *writable_page = *next->root_directory[page_id];
                else
                    writable_page->fill(invalid);
                next->root_directory[page_id] = writable_page;
            }
            require((*writable_page)[page_offset] == invalid);
            (*writable_page)[page_offset] = index;
        };
        for (size_t i = 0; i < inputs.size(); ++i) {
            RootSet unique;
            if (dense_root_batch)
                std::fill(
                    input_root_marks.begin(), input_root_marks.end(), 0u);
            else
                unique.reserve(inputs[i].roots.size());
            for (size_t r = 0; r < inputs[i].roots.size(); ++r) {
                check_cancelled();
                const uint32_t facet = inputs[i].facets[r];
                require(facet < source_roots);
                require(dense_root_batch ?
                    mark_root_once(input_root_marks, facet) :
                    unique.insert(facet).second);
                auto n = inputs[i].roots[r];
                const auto* inherited_root = previous ? previous->root(facet) : nullptr;
                compact_inherited_root = inherited_root && inherited_root->blocks &&
                    (options.compact_all_input_roots || (options.compact_inherited_pages &&
                     inherited_root->blocks->size() > previous->root_locality_target(*inherited_root)));
                // Optional sparse evacuation is deferred to the host repair:
                // one touched root cannot prove complete, private block ownership.
                inherited_remaps.clear(); // Bound scratch to one touched root.
                const GpuPaintArchiveRoot* shared_base_root = nullptr;
                if (!options.stable_page_addresses && compact_inherited_root &&
                    previous_has_cold && layout_domain_shared) {
                    const auto proof_started = PaintProfiling::timestamp_us();
                    ++next->growth.cold_reuse_graph_checks;
                    const auto* base_root = layout_base->root(facet);
                    bool shared = base_root && base_root->logical_digest.valid() && base_root->blocks;
                    bool cold_dependency = false;
                    if (shared) {
                        for (const auto& reference : *base_root->blocks) {
                            check_cancelled();
                            ++next->growth.cold_reuse_proof_blocks;
                            const uint32_t block = reference.block;
                            if (!archive_same_payload_at(*layout_base, *previous, block) ||
                                !archive_same_payload_at(*layout_base, *next, block)) {
                                shared = false;
                                break;
                            }
                            cold_dependency = cold_dependency ||
                                (!layout_base->blocks[block] &&
                                 block < layout_base->cold_blocks.size() &&
                                 layout_base->cold_blocks[block]);
                        }
                    }
                    if (shared && cold_dependency) {
                        shared_base_root = base_root;
                        ++next->growth.cold_reuse_graph_shared_roots;
                    }
                    next->growth.cold_reuse_proof_us += PaintProfiling::timestamp_us() - proof_started;
                }
                if (!options.stable_page_addresses)
                    remap(remap, n, i + 1u, 0u,
                        shared_base_root ? &shared_base_root->node : nullptr);
                uint32_t idx = next->root_offset(facet);
                if (idx == invalid) {
                    idx = static_cast<uint32_t>(next->roots.size());
                    next->roots.push_back({facet, n, {}, {}});
                    add_root_index(facet, idx);
                } else {
                    next->roots[idx].node = n;
                }
                const bool first_change = dense_root_batch ?
                    mark_root_once(changed_root_marks, idx) :
                    sparse_changed.insert(idx).second;
                if (first_change) changed.push_back(idx);
            }
        }
        // Drop construction-only ownership before the digest/dependency walk;
        // immutable root_directory pages and the compact changed list remain.
        decltype(inherited_remaps)().swap(inherited_remaps);
        SurfacePaintHostVector<uint64_t>().swap(input_root_marks);
        SurfacePaintHostVector<uint64_t>().swap(changed_root_marks);
        RootSet().swap(sparse_changed);
        SurfacePaintHostVector<
            std::shared_ptr<GpuPaintArchiveRootDirectoryPage>>().swap(
                directory_writes);
        // The final archive owns every copied reachable page. Release GPU
        // readback inputs and remap scratch before folding millions of roots so
        // their memory does not overlap the digest/dependency phase.
        input_replayable = false;
        std::vector<GpuPaintArchiveInput>().swap(inputs);
        SurfacePaintHostVector<
            SurfacePaintHostVector<uint32_t>>().swap(remaps);
        SurfacePaintHostVector<
            SurfacePaintHostVector<uint8_t>>().swap(visiting);
        decltype(added)().swap(added);
        decltype(added_ids)().swap(added_ids);
        decltype(reusable_ids)().swap(reusable_ids);
        if (remap_reader) {
            merge_archive_read_report(next->growth.reads, archive_read_report(*remap_reader));
            remap_reader.reset(); // Release payloads before parallel read windows.
        }
        struct RootEvidence {
            GpuPaintCanonicalRootDigest digest;
            std::shared_ptr<const GpuPaintArchiveBlockReferences> blocks;
        };
        SurfacePaintHostVector<RootEvidence> evidence;
        const auto prepare_digest_metadata = [&] {
            std::sort(changed.begin(), changed.end());
            changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
            if (options.accumulate_changed_roots && previous)
                merge_archive_root_indices(next->checkpoint_changed_root_indices, changed, source_roots);
            if (next->canonical_source)
                merge_archive_root_indices(next->canonical_replaced_roots, changed, source_roots);
            next->block_root_references.resize(next->blocks.size(), 0u);
            next->block_page_visits.resize(next->blocks.size(), 0u);
#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
            if (shared_reads)
                gpu_paint_archive_digest_test_point({GpuPaintArchiveDigestTestPoint::DigestMetadataAllocation,
                    0u, UINT32_MAX, workers, SIZE_MAX, 0u, 0u, GpuPaintArchiveDigestTestFailure::None});
#endif
            evidence.resize(changed.size());
        };
        diagnostic.stage = "digest_metadata";
        const auto metadata_rejections_before = surface_paint_host_memory_thread_rejections();
        try { prepare_digest_metadata(); }
        catch (const SurfacePaintHostMemoryExceeded&) {
            if (!shared_reads) throw;
            shared_reads.reset(); // Scope-free owner; remap cursor already retired.
#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
            gpu_paint_archive_digest_test_point({GpuPaintArchiveDigestTestPoint::DigestMetadataAllocation,
                1u, UINT32_MAX, 1u, SIZE_MAX, 0u, 0u, GpuPaintArchiveDigestTestFailure::HostMemory});
#endif
            surface_paint_host_memory_thread_rejections() = metadata_rejections_before;
            // Sorted union/resize are idempotent; no input or page replay.
            prepare_digest_metadata();
        }
        diagnostic.stage = "digest_dependencies";
        const uint64_t remap_directory_finished_us = profile_now();
        next->growth.changed_roots = changed.size();
        // Reduce once per worker; diagnostics must not add per-root scratch
        // arrays to a checkpoint containing millions of roots.
        std::atomic<uint64_t> observed_page_visits{0u}, observed_fold_candidates{0u};
        const bool deferred_dependencies = next->has_deferred_blocks();
        if (shared_reads && !shared_reads->covers(*next)) shared_reads.reset();
        // Count this one arena once, including a later serial retry's retained
        // peak. Cursor reports contain no duplicate arena capacity charges.
        next->growth.reads.cache_limit_bytes += shared_read_bytes;
        next->growth.reads.cache_peak_upper_bytes += shared_read_bytes;
        const uint64_t digest_copied_pages_hint = retained_add(
            next->growth.copied_input_pages, next->compacted_inherited_pages);
        uint64_t digest_scratch_estimate_bytes = 0u;
        uint64_t digest_headroom_observed_bytes = 0u;
        const uint32_t original_digest_workers = changed.size() >= 2048u ? workers : 1u;
        uint32_t digest_workers = original_digest_workers;
        // Few roots can share deferred subtrees; separate readers multiply cold reads.
        if (digest_workers == 1u && workers > 1u && changed.size() > 1u &&
            (!deferred_dependencies || shared_reads) && digest_copied_pages_hint >= 65536u &&
            surface_paint_host_memory_scope() == nullptr) {
            const uint32_t candidates = std::min<uint32_t>(workers,
                static_cast<uint32_t>(std::min<size_t>(changed.size(), UINT32_MAX)));
            // Scheduling estimate only: existing hard allocator limits still apply.
            // 24 bytes/block includes both indices and current MSVC vector growth.
            uint64_t per_worker = retained_add(
                retained_multiply(next->blocks.size(), 24u), 96u);
            if (deferred_dependencies)
                per_worker = retained_add(per_worker,
                    GpuPaintArchiveReadCursor::max_cold_diagnostic_bytes);
            digest_scratch_estimate_bytes = retained_multiply(candidates, per_worker);
            if (deferred_dependencies)
                digest_scratch_estimate_bytes = retained_add(
                    digest_scratch_estimate_bytes,
                    GpuPaintArchiveReadCursor::compact_max_cache_bytes);
            const auto memory = surface_paint_host_memory().stats();
            digest_headroom_observed_bytes = memory.limit_bytes -
                std::min(memory.limit_bytes, memory.used_bytes);
            if (digest_scratch_estimate_bytes <= digest_headroom_observed_bytes)
                digest_workers = candidates;
        }
        next->prepare_worker_count = std::max(next->prepare_worker_count,
            digest_workers);
        std::mutex reader_report_mutex;
        GpuPaintArchiveReadReport dependency_reads;
        const bool new_parallel_route = original_digest_workers == 1u && digest_workers > 1u;
        diagnostic.digest_initial_workers = digest_workers;
        enum class DigestFailure : uint8_t {
            None, HostMemory, PrivateQuota, Allocation, Cancelled, InvalidOrUnknown
        };
        const auto classify_digest_failure = [](const std::exception_ptr& error) noexcept {
            if (!error) return DigestFailure::None;
            try { std::rethrow_exception(error); }
            catch (const PreparationCancelled&) { return DigestFailure::Cancelled; }
            catch (const SurfacePaintHostMemoryScopeExceeded&) { return DigestFailure::PrivateQuota; }
            catch (const SurfacePaintHostMemoryExceeded&) { return DigestFailure::HostMemory; }
            catch (const std::bad_alloc&) { return DigestFailure::Allocation; }
            catch (...) { return DigestFailure::InvalidOrUnknown; }
        };
        const auto digest_failure_name = [](DigestFailure failure) noexcept {
            switch (failure) {
            case DigestFailure::None: return "none";
            case DigestFailure::HostMemory: return "host_memory";
            case DigestFailure::PrivateQuota: return "private_quota";
            case DigestFailure::Allocation: return "allocation";
            case DigestFailure::Cancelled: return "cancelled";
            default: return "invalid_or_unknown";
            }
        };
        struct DigestPartitionReport {
            bool entered = false, completed = false, reported = false;
            DigestFailure failure = DigestFailure::None;
            std::exception_ptr error;
            uint64_t page_visits = 0u, fold_candidates = 0u, host_rejections = 0u;
            uint64_t read_memory_denied_blocks = 0u, read_allocation_failed_blocks = 0u;
            GpuPaintArchiveReadReport reads;
        };
        struct DigestAttemptResult {
            DigestFailure failure = DigestFailure::None;
            std::exception_ptr error, fatal;
            bool cancelled = false, memory_only = false;
            uint64_t page_visits = 0u, fold_candidates = 0u, host_rejections = 0u, wall_us = 0u;
            uint64_t read_memory_denied_blocks = 0u, read_allocation_failed_blocks = 0u;
            GpuPaintArchiveReadReport reads;
        };
#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
        const auto emit_digest_test_event = [](
            GpuPaintArchiveDigestTestPoint point, uint32_t attempt, uint32_t partition,
            uint32_t attempt_workers, size_t ordinal,
            const std::atomic<uint32_t>& entered, const std::atomic<uint32_t>& reported,
            DigestFailure failure) {
            GpuPaintArchiveDigestTestFailure test_failure;
            switch (failure) {
            case DigestFailure::None: test_failure = GpuPaintArchiveDigestTestFailure::None; break;
            case DigestFailure::HostMemory: test_failure = GpuPaintArchiveDigestTestFailure::HostMemory; break;
            case DigestFailure::PrivateQuota: test_failure = GpuPaintArchiveDigestTestFailure::PrivateQuota; break;
            case DigestFailure::Allocation: test_failure = GpuPaintArchiveDigestTestFailure::Allocation; break;
            case DigestFailure::Cancelled: test_failure = GpuPaintArchiveDigestTestFailure::Cancelled; break;
            default: test_failure = GpuPaintArchiveDigestTestFailure::InvalidOrUnknown; break;
            }
            const GpuPaintArchiveDigestTestEvent event{point, attempt, partition,
                attempt_workers, ordinal, entered.load(std::memory_order_relaxed),
                reported.load(std::memory_order_relaxed), test_failure};
            if (point == GpuPaintArchiveDigestTestPoint::PartitionReported ||
                point == GpuPaintArchiveDigestTestPoint::AttemptJoined) {
                try { gpu_paint_archive_digest_test_point(event); }
                catch (...) { std::terminate(); }
            } else {
                gpu_paint_archive_digest_test_point(event);
            }
        };
#endif
        const auto run_digest_partition = [&](size_t begin, size_t end,
            uint32_t attempt_workers, uint32_t attempt, uint32_t partition,
            DigestPartitionReport* partition_report,
            std::atomic<uint32_t>* entered_partitions,
            std::atomic<uint32_t>* reported_partitions) {
            std::exception_ptr error;
            {
                SurfacePaintHostVector<uint32_t> block_marks, block_positions;
                GpuPaintArchiveBlockReferences used_blocks;
                std::optional<GpuPaintArchiveReadCursor> dependency_reader;
                uint32_t block_mark = 0u, visited_nodes = 0u;
                uint64_t page_visits = 0u, fold_candidates = 0u;
                const uint64_t rejections_before = partition_report ?
                    surface_paint_host_memory_thread_rejections() : 0u;
                const auto snapshot = [&]() noexcept {
                    if (!partition_report) return;
                    partition_report->page_visits = page_visits;
                    partition_report->fold_candidates = fold_candidates;
                    const uint64_t rejections_after = surface_paint_host_memory_thread_rejections();
                    partition_report->host_rejections = rejections_after >= rejections_before ?
                        rejections_after - rejections_before : 0u;
                    if (dependency_reader) {
                        partition_report->reads = archive_read_report(*dependency_reader);
                        partition_report->read_memory_denied_blocks = dependency_reader->stats().memory_denied_blocks;
                        partition_report->read_allocation_failed_blocks = dependency_reader->stats().allocation_failed_blocks;
                    }
                };
                try {
                    if (partition_report) {
                        partition_report->entered = true;
                        entered_partitions->fetch_add(1u, std::memory_order_relaxed);
#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
                        emit_digest_test_event(GpuPaintArchiveDigestTestPoint::PartitionEntered,
                            attempt, partition, attempt_workers, SIZE_MAX,
                            *entered_partitions, *reported_partitions, DigestFailure::None);
#endif
                    }
                    block_marks.assign(next->blocks.size(), 0u);
                    block_positions.assign(next->blocks.size(), 0u);
                    if (deferred_dependencies && begin != end) {
                        // One aggregate 64-block payload window, divided across consumers.
                        // Real ledger/scope headroom can select fewer slots; optional
                        // expansion pressure recycles already admitted cursor payloads.
                        dependency_reader.emplace(*next, GpuPaintArchiveReadCursor::select_cache_blocks(
                            std::max(1u, GpuPaintArchiveReadCursor::compact_cached_blocks / attempt_workers)),
                            shared_reads.get());
                        dependency_reader->enable_cold_read_diagnostics();
                    }
                    struct FoldedState {
                        bool uniform = false;
                        uint32_t state = UINT32_MAX;
                    };
                    const auto visit = [&](auto&& self, const GpuPaintArchiveNode& n,
                                           uint32_t depth, uint64_t child_path,
                                           uint32_t facet,
                                           GpuPaintCanonicalRootDigest& canonical_digest,
                                           bool& digest_complete) -> FoldedState {
                        if ((visited_nodes++ & 4095u) == 0u) check_cancelled();
                        require(depth <= 30u);
                        validate_node(n);
                        const auto canonical_before = canonical_digest;
                        gpu_paint_append_canonical_root_digest(
                            canonical_digest, facet, static_cast<uint16_t>(depth),
                            child_path, gpu_paint_sparse_logical_tag(n[1]), n[0]);
                        if (!mixed(n)) return {true, n[0]};
                        if (n[2] < source_pages) {
                            // A borrowed Phase-0 subtree was not captured by this archive.
                            // Its dependency remains renderable, but it cannot become a
                            // complete logical or semantic receipt.
                            digest_complete = false;
                            return {};
                        }
                        GpuPaintArchivePage loaded_page;
                        const GpuPaintArchivePage* page = next->page(n[2]);
                        if (!page) {
                            if (dependency_reader) {
                                const bool read = dependency_reader->read_page(n[2], loaded_page);
                                if (!read) dependency_reader->rethrow_read_allocation_failure();
                                require(read);
                            } else {
                                require(next->read_page(n[2], loaded_page));
                            }

                            page = &loaded_page;
                        }
                        require((*page)[17] == n[3] && ((*page)[18] & 7u) == 3u && (*page)[19] == 0u);
                        ++page_visits;
                        const uint32_t block =
                            (n[2] - source_pages) / kGpuPaintArchivePagesPerBlock;
                        require(block < block_marks.size());
                        if (block_marks[block] != block_mark) {
                            block_marks[block] = block_mark;
                            block_positions[block] = static_cast<uint32_t>(used_blocks.size());
                            used_blocks.emplace_back(block, 0u);
                        }
                        auto& visits = used_blocks[block_positions[block]].page_visits;
                        require(visits != UINT32_MAX);
                        ++visits;
                        bool children_uniform = true;
                        uint32_t uniform_state = UINT32_MAX;
                        const auto split = gpu_paint_sparse_subdivision(n[1]);
                        require(gpu_paint_archive_padding_valid(*page, split));
                        for (uint32_t c = 0; c < surface_paint_subdivision_child_count(split); ++c) {
                            const FoldedState child_state = self(
                                self, child(*page, c), depth + 1u,
                                child_path | (uint64_t(c) << (2u * depth)), facet,
                                canonical_digest, digest_complete);
                            if (!child_state.uniform) {
                                children_uniform = false;
                            } else if (uniform_state == UINT32_MAX) {
                                uniform_state = child_state.state;
                            } else if (uniform_state != child_state.state) {
                                children_uniform = false;
                            }
                        }
                        if (children_uniform && uniform_state != UINT32_MAX) {
                            ++fold_candidates;
                            canonical_digest = canonical_before;
                            gpu_paint_append_canonical_root_digest(
                                canonical_digest, facet, static_cast<uint16_t>(depth),
                                child_path, 1u, uniform_state);
                            return {true, uniform_state};
                        }
                        return {};
                    };
                    const auto& immutable_roots = static_cast<const GpuPaintWorkingPageArchive&>(*next).roots;
                    for (size_t i = begin; i < end; ++i) {
                        check_cancelled();
                        const auto& r = immutable_roots[changed[i]];
                        ++block_mark;
                        if (block_mark == 0u) {
                            std::fill(block_marks.begin(), block_marks.end(), 0u);
                            block_mark = 1u;
                        }
                        used_blocks.clear();
                        auto digest = gpu_paint_begin_canonical_root_digest();
                        bool complete = true;
                        visit(visit, r.node, 0u, 0u, r.facet, digest, complete);
                        evidence[i].digest = complete ? digest : GpuPaintCanonicalRootDigest {};
                        if (!used_blocks.empty()) {
                            auto references = archive_shared<GpuPaintArchiveBlockReferences>();
                            references->assign(used_blocks.begin(), used_blocks.end());
                            std::sort(references->begin(), references->end());
                            evidence[i].blocks = std::move(references);
                        }
                    #ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
                        if (partition_report) emit_digest_test_event(
                            GpuPaintArchiveDigestTestPoint::RootEvidenceReady, attempt, partition,
                            attempt_workers, i, *entered_partitions, *reported_partitions,
                            DigestFailure::None);
                    #endif
                    }
                    if (!partition_report) {
                        observed_page_visits.fetch_add(page_visits, std::memory_order_relaxed);
                        observed_fold_candidates.fetch_add(fold_candidates, std::memory_order_relaxed);
                        if (dependency_reader) {
                            std::lock_guard<std::mutex> lock(reader_report_mutex);
                            merge_archive_read_report(dependency_reads, archive_read_report(*dependency_reader), true);
                        }
                    }
                    if (partition_report) partition_report->completed = true;
                    snapshot();
                } catch (...) {
                    if (!partition_report) throw;
                    error = std::current_exception();
                    partition_report->error = error;
                    partition_report->failure = classify_digest_failure(error);
                    snapshot();
                }
            } // All worker scratch and its cursor retire before its report receipt.
            if (partition_report) {
                partition_report->reported = true;
                reported_partitions->fetch_add(1u, std::memory_order_relaxed);
#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
                emit_digest_test_event(GpuPaintArchiveDigestTestPoint::PartitionReported,
                    attempt, partition, attempt_workers, SIZE_MAX,
                    *entered_partitions, *reported_partitions, partition_report->failure);
#endif
            }
            if (error) std::rethrow_exception(error);
        };
        const auto run_digest_attempt = [&](uint32_t attempt_workers, uint32_t attempt) {
            std::array<DigestPartitionReport, 8u> reports{};
            std::atomic<uint32_t> entered{0u}, reported{0u};
            DigestAttemptResult result;
            const uint64_t started = profile_now();
            std::exception_ptr dispatch_error;
            try {
                archive_parallel_ranges(changed.size(), attempt_workers,
                    [&](size_t begin, size_t end) {
                        uint32_t partition = 0u;
                        while (partition + 1u < attempt_workers &&
                               begin != changed.size() * partition / attempt_workers)
                            ++partition;
                        require(begin == changed.size() * partition / attempt_workers);
                        run_digest_partition(begin, end, attempt_workers, attempt, partition,
                            &reports[partition], &entered, &reported);
                    });
            } catch (...) {
                // The complete helper has unwound its future vector here.
                dispatch_error = std::current_exception();
            }
            result.wall_us = profile_now() - started;
            bool any_failure = bool(dispatch_error), all_host_memory = true;
            for (uint32_t partition = 0u; partition < attempt_workers; ++partition) {
                const auto& part = reports[partition];
                result.page_visits += part.page_visits;
                result.fold_candidates += part.fold_candidates;
                result.host_rejections += part.host_rejections;
                result.read_memory_denied_blocks += part.read_memory_denied_blocks;
                result.read_allocation_failed_blocks += part.read_allocation_failed_blocks;
                merge_archive_read_report(result.reads, part.reads, true);
                if (!part.error) continue;
                any_failure = true;
                if (!result.error) result.error = part.error;
                if (part.failure == DigestFailure::Cancelled) result.cancelled = true;
                if (part.failure != DigestFailure::HostMemory) all_host_memory = false;
                if (part.failure != DigestFailure::HostMemory &&
                    part.failure != DigestFailure::Cancelled && !result.fatal) {
                    result.fatal = part.error;
                    result.failure = part.failure;
                }
            }
            const auto dispatch_failure = classify_digest_failure(dispatch_error);
            if (dispatch_error) {
                if (!result.error) result.error = dispatch_error;
                if (dispatch_failure == DigestFailure::Cancelled) result.cancelled = true;
                if (dispatch_failure != DigestFailure::HostMemory) all_host_memory = false;
                if (dispatch_failure != DigestFailure::HostMemory &&
                    dispatch_failure != DigestFailure::Cancelled && !result.fatal) {
                    result.fatal = dispatch_error;
                    result.failure = dispatch_failure;
                }
            }
            // A handled parallel refusal can yield to a requested cancel after
            // its TLS delta is demoted. Preserve the serial attempt's actual
            // causal failure and fresh TLS refusal if cancellation arrives later.
            if (attempt == 0u && options.cancel && options.cancel->load(std::memory_order_relaxed))
                result.cancelled = true;
            if (result.cancelled) result.failure = DigestFailure::Cancelled;
            else if (!result.fatal && any_failure) result.failure = DigestFailure::HostMemory;
            result.memory_only = any_failure && all_host_memory && !result.cancelled && !result.fatal;
#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
            emit_digest_test_event(GpuPaintArchiveDigestTestPoint::AttemptJoined,
                attempt, UINT32_MAX, attempt_workers, SIZE_MAX, entered, reported, result.failure);
#endif
            return result;
        };
        const auto retain_failed_attempt = [&](const DigestAttemptResult& failed) noexcept {
            ++diagnostic.digest_failed_attempts;
            diagnostic.digest_failed_reason = digest_failure_name(failed.failure);
            diagnostic.digest_failed_page_visits += failed.page_visits;
            diagnostic.digest_failed_fold_candidates += failed.fold_candidates;
            diagnostic.digest_failed_host_rejections += failed.host_rejections;
            diagnostic.digest_failed_wall_us += failed.wall_us;
            diagnostic.digest_failed_read_memory_denied_blocks += failed.read_memory_denied_blocks;
            diagnostic.digest_failed_read_allocation_failed_blocks += failed.read_allocation_failed_blocks;
            merge_archive_read_report(diagnostic.digest_failed_reads, failed.reads);
        };
        if (new_parallel_route || shared_reads) {
            const uint64_t caller_rejections_before = surface_paint_host_memory_thread_rejections();
            const auto initial = run_digest_attempt(digest_workers, 0u);
            merge_archive_read_report(next->growth.reads, initial.reads);
            if (initial.error || initial.cancelled) {
                retain_failed_attempt(initial);
                // Every launched worker has joined; no evidence survives replay.
                for (auto& entry : evidence) entry = {};
                observed_page_visits.store(0u, std::memory_order_relaxed);
                observed_fold_candidates.store(0u, std::memory_order_relaxed);
                dependency_reads = {};
                surface_paint_host_memory_thread_rejections() = caller_rejections_before;
                if (initial.cancelled) throw PreparationCancelled{};
                if (initial.fatal) std::rethrow_exception(initial.fatal);
                if (!initial.memory_only) std::rethrow_exception(initial.error);
                check_cancelled();
                ++diagnostic.digest_retry_count;
                // All readers joined; free the optional arena before the
                // unchanged serial reader admits its own bounded payloads.
                shared_reads.reset();
                const auto serial = run_digest_attempt(1u, 1u);
                merge_archive_read_report(next->growth.reads, serial.reads);
                if (serial.error || serial.cancelled) {
                    retain_failed_attempt(serial);
                    if (serial.cancelled) throw PreparationCancelled{};
                    if (serial.fatal) std::rethrow_exception(serial.fatal);
                    std::rethrow_exception(serial.error);
                }
                diagnostic.digest_successful_workers = 1u;
                observed_page_visits.store(serial.page_visits, std::memory_order_relaxed);
                observed_fold_candidates.store(serial.fold_candidates, std::memory_order_relaxed);
            } else {
                diagnostic.digest_successful_workers = digest_workers;
                observed_page_visits.store(initial.page_visits, std::memory_order_relaxed);
                observed_fold_candidates.store(initial.fold_candidates, std::memory_order_relaxed);
            }
        } else {
            // Preserve the legacy dense/serial route's error selection and quotas.
            archive_parallel_ranges(changed.size(), digest_workers,
                [&](size_t begin, size_t end) {
                    run_digest_partition(begin, end, digest_workers, 0u, 0u,
                        nullptr, nullptr, nullptr);
                });
            merge_archive_read_report(next->growth.reads, dependency_reads);
            diagnostic.digest_successful_workers = digest_workers;
        }
        diagnostic.stage = "semantic_adoption";
        shared_reads.reset(); // Joined readers no longer need scratch during evidence adoption.
        next->growth.changed_page_visits = observed_page_visits.load(std::memory_order_relaxed);
        next->growth.uniform_fold_candidates = observed_fold_candidates.load(std::memory_order_relaxed);
        for (size_t i = 0u; i < changed.size(); ++i) {
            check_cancelled();
            const uint32_t idx = changed[i];
            auto& r = next->roots[idx];
            const auto* prior_root = previous ? previous->root(r.facet) : nullptr;
            if (prior_root && prior_root->logical_digest.valid() &&
                evidence[i].digest.valid() && prior_root->logical_digest == evidence[i].digest)
                ++next->growth.semantic_unchanged_roots;
            if (idx < inherited_root_count) {
                const size_t old_count = r.blocks ? r.blocks->size() : 0u;
                require(old_count <
                    next->root_block_reference_histogram.size() &&
                    next->root_block_reference_histogram[old_count] != 0u);
                --next->root_block_reference_histogram[old_count];
            }
            if (r.blocks)
                for (const auto& reference : *r.blocks) {
                    const uint32_t b = reference.block;
                    require(next->block_root_references[b] != 0u);
                    --next->block_root_references[b];
                    if (next->page_visit_counts_valid) {
                        require(reference.page_visits != 0u && next->block_page_visits[b] >= reference.page_visits);
                        next->block_page_visits[b] -= reference.page_visits;
                    }
                }
            r.logical_digest = evidence[i].digest;
            if (semantic_enabled) {
                const auto* old_root = prior_root;
                const auto before = old_root != nullptr ?
                    old_root->logical_digest :
                    page_semantic_default_root_digest(
                        r.facet,
                        previous->page_semantic_tree->default_state);
                require((old_root == nullptr || before.valid()) &&
                    r.logical_digest.valid() &&
                    semantic_builder.replace_root(
                        r.facet, before, r.logical_digest));
            }
            r.blocks = std::move(evidence[i].blocks);
            if (r.blocks)
                for (const auto& reference : *r.blocks) {
                    ++next->block_root_references[reference.block];
                    next->block_page_visits[reference.block] += reference.page_visits;
                }
            const uint32_t root_block_count = r.blocks ?
                static_cast<uint32_t>(r.blocks->size()) : 0u;
            if (next->root_block_reference_histogram.size() <=
                root_block_count)
                next->root_block_reference_histogram.resize(
                    size_t(root_block_count) + 1u, 0u);
            ++next->root_block_reference_histogram[root_block_count];
            next->max_root_block_references = std::max<uint32_t>(
                next->max_root_block_references,
                root_block_count);
        }
        while (next->max_root_block_references != 0u &&
               next->root_block_reference_histogram[
                   next->max_root_block_references] == 0u)
            --next->max_root_block_references;
        if (!options.accumulate_changed_roots || !previous)
            next->checkpoint_changed_root_indices.swap(changed);
        decltype(changed)().swap(changed);

        if (semantic_enabled) {
            next->page_semantic_tree = semantic_builder.finish();
            require(next->page_semantic_tree != nullptr &&
                next->page_semantic_tree->valid());
        }
        const uint64_t digest_semantic_finished_us = profile_now();
        diagnostic.stage = "final_archive_layout";
        check_capacity("final_archive_layout", next->roots.size(), next->blocks.size());
        next->host_bytes = 0;
        uint64_t root_block_references = 0u;
        for (size_t b = 0; b < next->blocks.size(); ++b) {
            root_block_references = retained_add(
                root_block_references, next->block_root_references[b]);
            if (next->block_root_references[b] == 0u) {
                if (next->has_block(static_cast<uint32_t>(b))) {
                    ++next->growth.retired_blocks;
                    if (next->blocks[b]) next->growth.retired_payload_bytes +=
                        next->blocks[b]->size() * sizeof(GpuPaintArchivePage);
                }
                next->blocks[b].reset();
                if (b < next->cold_blocks.size()) next->cold_blocks[b].reset();
                if (b < next->canonical_live_blocks.size()) next->canonical_live_blocks[b] = 0u;
            }
            if (next->blocks[b]) {
                const uint64_t payload = next->blocks[b]->size() * sizeof(GpuPaintArchivePage);
                if (next->page_visit_counts_valid) {
                    const uint64_t pages = next->blocks[b]->size();
                    const uint64_t visits = next->block_page_visits[b];
                    next->growth.live_page_visits += visits;
                    const uint64_t dead_pages = pages - std::min(pages, visits);
                    next->growth.dead_page_lower_bound += dead_pages;
                    if (next->blocks[b].use_count() == 1u)
                        next->growth.exclusive_dead_page_lower_bound += dead_pages;
                    else
                        next->growth.shared_dead_page_lower_bound += dead_pages;
                    if (pages >= 64u && visits <= pages / 2u) ++next->growth.sparse_blocks;
                }
                next->host_bytes += payload;
                ++next->growth.materialized_blocks;
                const uint64_t capacity =
                    next->blocks[b]->capacity() * sizeof(GpuPaintArchivePage);
                next->growth.capacity_bytes += capacity;
                if (next->blocks[b].use_count() == 1u)
                    next->growth.exclusive_capacity_bytes += capacity;
                else
                    next->growth.shared_capacity_bytes += capacity;
                if (previous && b < previous->blocks.size() && next->blocks[b] == previous->blocks[b])
                    next->growth.shared_payload_bytes += payload;
            } else if (next->has_block(static_cast<uint32_t>(b))) {
                ++next->growth.lazy_blocks;
            }
        }
        next->retained_metadata_bytes = archive_metadata_bytes(
            *next, root_block_references);
        const uint64_t accounting_finished_us = profile_now();
        PaintProfiling::log_info([&](auto& log) {
            const auto& g = next->growth;
            log << "phase=gpu_paint_archive_growth result=prepared"
                << " archive_id=" << reinterpret_cast<uintptr_t>(next.get())
                << " archive_revision=" << next->revision
                << " predecessor_revision=" << (previous ? previous->revision : 0u)
                << " stable_addresses=" << options.stable_page_addresses
                << " prepare_clone_init_us=" << clone_init_finished_us - prepare_started_us
                << " prepare_remap_directory_us=" << remap_directory_finished_us - clone_init_finished_us
                << " prepare_digest_semantic_us=" << digest_semantic_finished_us - remap_directory_finished_us
                << " digest_workers=" << digest_workers
                << " shared_deferred_read_bytes=" << shared_read_bytes
                << " shared_deferred_read_policy=preadmitted_immutable_once_v1"
                << " digest_copied_pages_hint=" << digest_copied_pages_hint
                << " digest_scratch_estimate_bytes=" << digest_scratch_estimate_bytes
                << " digest_headroom_observed_bytes=" << digest_headroom_observed_bytes
                << " digest_initial_workers=" << diagnostic.digest_initial_workers
                << " digest_successful_workers=" << diagnostic.digest_successful_workers
                << " digest_retry_count=" << diagnostic.digest_retry_count
                << " digest_failed_attempts=" << diagnostic.digest_failed_attempts
                << " digest_failed_reason=" << diagnostic.digest_failed_reason
                << " digest_failed_page_visits=" << diagnostic.digest_failed_page_visits
                << " digest_failed_fold_candidates=" << diagnostic.digest_failed_fold_candidates
                << " digest_failed_host_rejections=" << diagnostic.digest_failed_host_rejections
                << " digest_failed_wall_us=" << diagnostic.digest_failed_wall_us
                << " digest_failed_read_memory_denied_blocks=" << diagnostic.digest_failed_read_memory_denied_blocks
                << " digest_failed_read_allocation_failed_blocks=" << diagnostic.digest_failed_read_allocation_failed_blocks
                << " prepare_accounting_us=" << accounting_finished_us - digest_semantic_finished_us
                << " prepare_body_us=" << accounting_finished_us - prepare_started_us
                << " prepare_timing_scope=body_before_log prepare_times_disjoint=1 prepare_parallel_wall=1"
                << " previous_payload_bytes=" << g.previous_payload_bytes
                << " payload_bytes=" << next->host_bytes << " capacity_bytes=" << g.capacity_bytes
                << " capacity_slack_bytes=" << g.capacity_bytes - next->host_bytes
                << " input_pages=" << g.input_pages << " copied_input_pages=" << g.copied_input_pages
                << " stable_cloned_pages=" << g.stable_cloned_pages
                << " inherited_repacked_pages=" << next->compacted_inherited_pages
                << " cold_reuse_policy=complete_root_backing_and_exact_subtree_v1"
                << " cold_reused_subtrees=" << g.cold_reused_subtrees
                << " cold_reuse_graph_checks=" << g.cold_reuse_graph_checks
                << " cold_reuse_graph_shared_roots=" << g.cold_reuse_graph_shared_roots
                << " cold_reuse_proof_blocks=" << g.cold_reuse_proof_blocks
                << " cold_reuse_proof_us=" << g.cold_reuse_proof_us
                << " changed_roots=" << g.changed_roots << " semantic_unchanged_roots=" << g.semantic_unchanged_roots
                << " changed_page_visits=" << g.changed_page_visits << " uniform_fold_candidates=" << g.uniform_fold_candidates
                << " materialized_blocks=" << g.materialized_blocks << " lazy_blocks=" << g.lazy_blocks
                << " retired_blocks=" << g.retired_blocks << " retired_payload_bytes=" << g.retired_payload_bytes
                << " shared_payload_bytes=" << g.shared_payload_bytes
                << " raw_exclusive_capacity_bytes=" << g.exclusive_capacity_bytes
                << " raw_shared_capacity_bytes=" << g.shared_capacity_bytes
                << " page_visit_counts_valid=" << next->page_visit_counts_valid
                << " live_page_visits=" << g.live_page_visits
                << " dead_page_lower_bound=" << g.dead_page_lower_bound
                << " exclusive_dead_page_lower_bound=" << g.exclusive_dead_page_lower_bound
                << " shared_dead_page_lower_bound=" << g.shared_dead_page_lower_bound
                << " sparse_blocks=" << g.sparse_blocks
                << " sparse_repacked_roots=" << g.sparse_repacked_roots
                << " sparse_repack_admitted_bytes=" << g.sparse_repack_admitted_bytes
                << " retained_metadata_bytes=" << next->retained_metadata_bytes
                << " checkpoint_manifest_roots=" << next->checkpoint_changed_root_indices.size()
                << " checkpoint_manifest_capacity_bytes=" <<
                    next->checkpoint_changed_root_indices.capacity() * sizeof(uint32_t)
                << " canonical_manifest_roots=" << next->canonical_replaced_roots.size()
                << " canonical_manifest_capacity_bytes=" <<
                    next->canonical_replaced_roots.capacity() * sizeof(uint32_t)
                << " logical_nodes=" << (next->page_semantic_tree ? next->page_semantic_tree->identity.logical_node_count : 0u)
                << " scope=one_prepare retired_may_be_history_owned=1 fold_candidates_not_reclaim_proof=1";
            log_archive_read_report(log, g.reads, new_parallel_route ?
                "remap_and_all_dependency_attempts_v2" : "remap_and_dependency_walk");
            log_archive_read_report(log, diagnostic.digest_failed_reads,
                "failed_dependency_attempts_v2", "digest_failed_reader_");
        });
        diagnostic.stage = "complete";
        diagnostic.failure = GpuPaintArchivePrepareFailure::None;
        return next;
    } catch (const PreparationCancelled&) {
        diagnostic.failure = GpuPaintArchivePrepareFailure::Cancelled;
        log_rejection();
        return {};
    } catch (const CapacityExceeded& failed) {
        diagnostic.failure = failed.failure;
        log_rejection();
        return {};
    } catch (const SurfacePaintHostMemoryScopeExceeded& error) {
        diagnostic.memory_rejection = error.rejection;
        diagnostic.failure = GpuPaintArchivePrepareFailure::HostMemory;
        log_rejection();
        return {};
    } catch (const SurfacePaintHostMemoryExceeded& error) {
        diagnostic.memory_rejection = error.rejection;
        if (shared_remap_attempt && input_replayable) {
            // No input copy: remap has not released the original immutable
            // packet. Failed private owners and the arena already unwound.
#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
            gpu_paint_archive_digest_test_point({GpuPaintArchiveDigestTestPoint::SharedRemapAllocation,
                1u, UINT32_MAX, 1u, SIZE_MAX, 0u, 0u, GpuPaintArchiveDigestTestFailure::HostMemory});
#endif
            auto serial_options = options;
            serial_options.max_workers = 1u;
            surface_paint_host_memory_thread_rejections() = prepare_rejections_before;
            return prepare(previous, source_roots, source_pages,
                std::move(inputs), serial_options, &diagnostic);
        }
        diagnostic.failure = GpuPaintArchivePrepareFailure::HostMemory;
        log_rejection();
        // Parallel allocations charge the shared ledger but have private TLS
        // rejection counters. Forward the admission signal to the caller.
        ++surface_paint_host_memory_thread_rejections();
        return {};
    } catch (const std::bad_alloc&) {
        diagnostic.failure = GpuPaintArchivePrepareFailure::Allocation;
        log_rejection();
        return {};
    } catch (...) {
        if (diagnostic.failure == GpuPaintArchivePrepareFailure::None)
            diagnostic.failure = GpuPaintArchivePrepareFailure::InvalidArchive;
        log_rejection();
        return {};
    }
}
} // namespace Slic3r::GUI
