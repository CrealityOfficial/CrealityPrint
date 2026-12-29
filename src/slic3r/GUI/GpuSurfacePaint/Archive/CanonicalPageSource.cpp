#include "../Rendering/CompactSubdivision.hpp"
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#include "CanonicalPageSource.hpp"
#include "CanonicalRootProjectionCache.hpp"
#include "PageCompatibilityArtifacts.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Slic3r::GUI {

std::shared_ptr<GpuPaintPageCompatibilityArtifacts>
CanonicalPageSource::compatibility_artifacts() const noexcept
{
    const auto rejections = surface_paint_host_memory_thread_rejections();
    try {
        std::lock_guard<std::mutex> lock(m_cache_mutex);
        if (!m_compatibility_artifacts)
            m_compatibility_artifacts = std::make_shared<GpuPaintPageCompatibilityArtifacts>();
        return m_compatibility_artifacts;
    } catch (...) {
        surface_paint_host_memory_thread_rejections() = rejections;
        return {};
    }
}

std::shared_ptr<GpuPaintCanonicalRootProjectionCache>
CanonicalPageSource::root_projection_cache() const noexcept
{
    const auto rejections = surface_paint_host_memory_thread_rejections();
    try {
        std::lock_guard<std::mutex> lock(m_cache_mutex);
        if (!m_root_projection_cache)
            m_root_projection_cache = std::make_shared<GpuPaintCanonicalRootProjectionCache>();
        return m_root_projection_cache;
    } catch (...) {
        surface_paint_host_memory_thread_rejections() = rejections;
        return {};
    }
}
namespace {
constexpr uint32_t invalid = std::numeric_limits<uint32_t>::max();
void require(bool valid) { if (!valid) throw std::runtime_error("invalid canonical paint page source"); }
template<class T, class... Args>
std::shared_ptr<T> archive_shared(Args&&... args)
{
    return std::allocate_shared<T>(
        SurfacePaintHostAllocator<T, SurfacePaintHostMemoryKind::Archive>{},
        std::forward<Args>(args)...);
}
uint32_t bit_count(uint64_t value)
{
    // Portable C++17: no CPU instruction or platform API is required.
    value -= (value >> 1u) & 0x5555555555555555ull;
    value = (value & 0x3333333333333333ull) + ((value >> 2u) & 0x3333333333333333ull);
    value = (value + (value >> 4u)) & 0x0f0f0f0f0f0f0f0full;
    return static_cast<uint32_t>((value * 0x0101010101010101ull) >> 56u);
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
uint64_t archive_metadata_bytes(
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
        archive.canonical_live_blocks.capacity(), sizeof(uint8_t)));
    bytes = retained_add(bytes, retained_multiply(
        archive.canonical_replaced_roots.capacity(), sizeof(uint32_t)));
    bytes = retained_add(bytes, retained_multiply(
        archive.block_root_references.capacity(), sizeof(uint32_t)));
    bytes = retained_add(bytes, retained_multiply(
        archive.block_page_visits.capacity(), sizeof(uint64_t)));
    bytes = retained_add(bytes, retained_multiply(
        archive.root_block_reference_histogram.capacity(), sizeof(uint32_t)));
    uint64_t root_block_references = 0u;
    for (uint32_t references : archive.block_root_references)
        root_block_references = retained_add(
            root_block_references, references);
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
GpuPaintArchiveNode uniform_node(SurfacePaintState state)
{
    require(surface_paint_hierarchy_state_is_valid(state));
    return {static_cast<uint32_t>(state), 1u, invalid, 0u};
}
GpuPaintCanonicalRootDigest default_root_digest(
    uint32_t facet, SurfacePaintState state)
{
    auto digest = gpu_paint_begin_canonical_root_digest();
    gpu_paint_append_canonical_root_digest(
        digest, facet, 0u, 0u, 1u, static_cast<uint32_t>(state));
    return digest;
}
}

std::shared_ptr<const GpuPaintWorkingPageArchive> CanonicalPageSource::create(
    const SurfacePaintSparseStructuralSnapshotReceipt& receipt,
    uint32_t root_count, uint32_t source_page_capacity,
    const std::atomic<bool>* cancelled)
{
    const auto stop_requested = [&] { return cancelled && cancelled->load(std::memory_order_relaxed); };
    if (stop_requested()) return {};
    if (!receipt.valid() || root_count == 0u || source_page_capacity == 0u ||
        source_page_capacity >= uint32_t(std::numeric_limits<int32_t>::max()) / kGpuPaintArchivePageWords)
        return {};
    // Observation only: the existing allocator/global gates enforce all bytes.
    const bool trace = PaintProfiling::enabled();
    SurfacePaintHostMemoryScope observation(UINT64_MAX);
    if (!trace) observation.close();
    const auto started = trace ? PaintProfiling::timestamp_us() : 0u;
    const auto checkpoint = [&](const char* boundary) {
        if (!trace) return;
        const auto ledger = surface_paint_host_memory().stats();
        const auto machine = surface_paint_query_host_memory();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_canonical_source_memory boundary=" << boundary
                << " source_facets=" << root_count
                << " canonical_nodes=" << receipt.snapshot().nodes.size()
                << " producer_live_bytes=" << observation.used_bytes
                << " producer_peak_bytes=" << observation.peak_bytes
                << " producer_scope_valid=" << observation.valid
                << " host_ledger_bytes=" << ledger.used_bytes
                << " host_ledger_limit_bytes=" << ledger.limit_bytes
                << " host_archive_bytes=" << ledger.by_kind[size_t(SurfacePaintHostMemoryKind::Archive)]
                << " host_directory_bytes=" << ledger.by_kind[size_t(SurfacePaintHostMemoryKind::Directory)]
                << " host_scratch_bytes=" << ledger.by_kind[size_t(SurfacePaintHostMemoryKind::Scratch)]
                << " system_available_bytes=" << machine.available_bytes
                << " system_available_valid=" << machine.available_valid
                << " elapsed_us=" << PaintProfiling::timestamp_us() - started
                << " receipt_shared=1 receipt_payload_charged_again=0";
        });
    };
    checkpoint("begin");
    try {
        auto source = std::shared_ptr<CanonicalPageSource>(new CanonicalPageSource);
        auto archive = std::make_shared<GpuPaintWorkingPageArchive>();
        source->m_receipt = receipt;
        source->m_source_page_capacity = source_page_capacity;
        source->m_source_root_count = root_count;
        source->m_default_state =
            static_cast<uint32_t>(receipt.snapshot().default_state);
        archive->source_page_capacity = source_page_capacity;
        archive->source_root_count = root_count;
        archive->revision = 1u;
        archive->root_directory.resize(
            root_count / kGpuPaintArchiveRootDirectoryPageSize +
            (root_count % kGpuPaintArchiveRootDirectoryPageSize != 0u));
        const auto& nodes = receipt.snapshot().nodes;
        const size_t words = nodes.size() / 64u + (nodes.size() % 64u != 0u);
        source->m_mixed_bits.assign(words, 0u);
        source->m_mixed_ranks.reserve(words + 1u);
        checkpoint("rank_directory_allocated");
        uint32_t mixed = 0u, current_facet = invalid;
        uint32_t directory_page_id = invalid;
        std::shared_ptr<GpuPaintArchiveRootDirectoryPage> directory_page;
        size_t index = 0u;
        const auto close_root = [&](size_t end) {
            if (source->m_roots.empty()) return;
            auto& root = source->m_roots.back();
            root.end = end;
            root.page_count = mixed - root.first_page;
            require(end > root.begin && root.page_count <= end - root.begin);
        };
        for (auto it = nodes.begin(); it != nodes.end(); ++it, ++index) {
            // Cancellation retires the unpublished index without waiting for a
            // whole large snapshot scan. The flag is owned by the CPU producer.
            if ((index & 4095u) == 0u && stop_requested()) return {};
            if ((index & 63u) == 0u) source->m_mixed_ranks.push_back(mixed);
            if (it->key.facet_id != current_facet) {
                close_root(index);
                require(it->key.facet_id < root_count &&
                    (current_facet == invalid || it->key.facet_id > current_facet) &&
                    it->key == surface_paint_root_cell_key(it->key.facet_id));
                current_facet = it->key.facet_id;
                source->m_roots.push_back({index, index, mixed, 0u});
                GpuPaintArchiveNode node = it->kind == SurfacePaintHierarchyNodeKind::Mixed ?
                    GpuPaintArchiveNode{255u, gpu_paint_sparse_mixed_tag(it->subdivision), source_page_capacity + mixed, 1u} : uniform_node(it->state);
                const uint32_t root_index = static_cast<uint32_t>(archive->roots.size());
                archive->roots.push_back({current_facet, node, {},
                    gpu_paint_begin_canonical_root_digest()});
                const uint32_t page_id = current_facet / kGpuPaintArchiveRootDirectoryPageSize;
                if (page_id != directory_page_id) {
                    directory_page_id = page_id;
                    directory_page = archive_shared<GpuPaintArchiveRootDirectoryPage>();
                    directory_page->fill(invalid);
                    archive->root_directory[page_id] = directory_page;
                }
                (*directory_page)[current_facet % kGpuPaintArchiveRootDirectoryPageSize] = root_index;
            }
            gpu_paint_append_canonical_root_digest(
                archive->roots.back().logical_digest, it->key.facet_id,
                it->key.level, it->key.child_path,
                it->kind == SurfacePaintHierarchyNodeKind::Mixed ? gpu_paint_sparse_mixed_tag(it->subdivision) : 1u,
                static_cast<uint32_t>(it->state));
            if (it->kind == SurfacePaintHierarchyNodeKind::Mixed) {
                require(uint64_t(source_page_capacity) + mixed + kGpuPaintArchivePagesPerBlock <
                    uint64_t(std::numeric_limits<int32_t>::max()) / kGpuPaintArchivePageWords);
                source->m_mixed_bits[index / 64u] |= uint64_t{1} << (index & 63u);
                ++mixed;
            }
        }
        close_root(index);
        source->m_mixed_ranks.push_back(mixed);
        source->m_page_count = mixed;
        source->m_block_count = mixed / kGpuPaintArchivePagesPerBlock + (mixed % kGpuPaintArchivePagesPerBlock != 0u);
        checkpoint("root_index_complete");
        archive->blocks.resize(source->m_block_count); // deliberately unmaterialized
        archive->canonical_live_blocks.assign(source->m_block_count, 1u);
        archive->block_root_references.assign(source->m_block_count, 0u);
        archive->block_page_visits.assign(source->m_block_count, 0u);
        require(uint64_t(root_count) + archive->roots.size() * 5u +
            uint64_t(source->m_block_count) * kGpuPaintArchiveBlockWords < uint64_t(std::numeric_limits<int32_t>::max()));
        GpuPaintPageSemanticChunkTreeBuilder semantic_builder;
        require(semantic_builder.begin_default(
            root_count,
            static_cast<uint32_t>(receipt.snapshot().default_state)));
        for (size_t i = 0u; i < source->m_roots.size(); ++i) {
            if ((i & 4095u) == 0u && stop_requested()) return {};
            auto& archive_root = archive->roots[i];
            require(archive_root.logical_digest.valid() &&
                semantic_builder.replace_root(
                    archive_root.facet,
                    default_root_digest(archive_root.facet,
                        receipt.snapshot().default_state),
                    archive_root.logical_digest));
            const auto& range = source->m_roots[i];
            uint32_t root_block_count = 0u;
            if (range.page_count != 0u) {
                const uint32_t first =
                    range.first_page / kGpuPaintArchivePagesPerBlock;
                const uint32_t last =
                    (range.first_page + range.page_count - 1u) /
                    kGpuPaintArchivePagesPerBlock;
                auto blocks =
                    archive_shared<GpuPaintArchiveBlockReferences>();
                blocks->reserve(last - first + 1u);
                for (uint32_t b = first; b <= last; ++b) {
                    const uint32_t lo = std::max(range.first_page, b * kGpuPaintArchivePagesPerBlock);
                    const uint32_t hi = std::min(range.first_page + range.page_count,
                        (b + 1u) * kGpuPaintArchivePagesPerBlock);
                    blocks->emplace_back(b, hi - lo);
                    ++archive->block_root_references[b];
                    archive->block_page_visits[b] += hi - lo;
                }
                root_block_count = static_cast<uint32_t>(blocks->size());
                archive->roots[i].blocks = std::move(blocks);
            }
            if (archive->root_block_reference_histogram.size() <=
                root_block_count)
                archive->root_block_reference_histogram.resize(
                    size_t(root_block_count) + 1u, 0u);
            ++archive->root_block_reference_histogram[root_block_count];
            archive->max_root_block_references = std::max(
                archive->max_root_block_references, root_block_count);
        }
        archive->page_semantic_tree = semantic_builder.finish();
        require(archive->page_semantic_tree != nullptr &&
            archive->page_semantic_tree->valid());
        source->m_page_semantic_tree = archive->page_semantic_tree;
        archive->canonical_source = source;
        archive->canonical_origin_token = std::make_shared<const uint8_t>(0u);
        source->m_origin_token = archive->canonical_origin_token;
        archive->retained_metadata_bytes =
            archive_metadata_bytes(*archive);
        source->m_created_archive = archive;
        if (trace) {
            uint64_t references_payload = 0u, reference_owners = 0u;
            uint64_t root_record_capacity = 0u, root_record_blocks = 0u;
            for (const auto& block : archive->roots.block_owners()) {
                if (!block) continue;
                ++root_record_blocks;
                root_record_capacity += uint64_t(block->capacity()) * sizeof(GpuPaintArchiveRoot);
            }
            for (size_t root_index = 0u; root_index < archive->roots.size(); ++root_index) {
                const auto& root = archive->roots[root_index];
                if (!root.blocks) continue;
                ++reference_owners;
                references_payload += uint64_t(root.blocks->capacity()) * sizeof(GpuPaintArchiveBlockReference);
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_canonical_source_components"
                    << " source_facets=" << root_count << " explicit_roots=" << source->m_roots.size()
                    << " root_ranges_capacity_bytes=" << source->m_roots.capacity() * sizeof(RootRange)
                    << " mixed_bits_capacity_bytes=" << source->m_mixed_bits.capacity() * sizeof(uint64_t)
                    << " mixed_rank_capacity_bytes=" << source->m_mixed_ranks.capacity() * sizeof(uint32_t)
                    << " root_table_owner_directory_capacity_bytes=" << archive->roots.retained_directory_bytes()
                    << " root_table_record_capacity_bytes=" << root_record_capacity
                    << " root_table_record_blocks=" << root_record_blocks
                    << " root_table_record_element_bytes=" << sizeof(GpuPaintArchiveRoot)
                    << " root_reference_owners=" << reference_owners
                    << " root_reference_payload_capacity_bytes=" << references_payload
                    << " archive_metadata_estimate_bytes=" << archive->retained_metadata_bytes
                    << " source_retained_estimate_bytes=" << source->retained_bytes()
                    << " semantic_tree_bytes=" << (archive->page_semantic_tree ? archive->page_semantic_tree->retained_bytes() : 0u)
                    << " producer_live_includes_control_blocks=1 estimates_are_not_peak=1 shared_tree_count_once=1";
            });
        }
        checkpoint("ready_before_local_cleanup");
        observation.close();
        return archive;
    } catch (...) {
        checkpoint("failed_after_candidate_cleanup");
        return {};
    }
}

std::shared_ptr<const GpuPaintWorkingPageArchive>
CanonicalPageSource::create_default(
    uint32_t root_count, SurfacePaintState default_state,
    uint32_t source_page_capacity, const std::atomic<bool>* cancelled)
{
    const auto stop_requested = [&] {
        return cancelled != nullptr &&
            cancelled->load(std::memory_order_relaxed);
    };
    if (stop_requested() || root_count == 0u ||
        source_page_capacity == 0u ||
        source_page_capacity >=
            uint32_t(std::numeric_limits<int32_t>::max()) /
                kGpuPaintArchivePageWords ||
        !surface_paint_hierarchy_state_is_valid(default_state))
        return {};
    try {
        auto source = std::shared_ptr<CanonicalPageSource>(
            new CanonicalPageSource);
        auto archive = std::make_shared<GpuPaintWorkingPageArchive>();
        source->m_source_page_capacity = source_page_capacity;
        source->m_source_root_count = root_count;
        source->m_default_state = static_cast<uint32_t>(default_state);
        archive->source_page_capacity = source_page_capacity;
        archive->source_root_count = root_count;
        archive->revision = 1u;
        archive->root_directory.resize(
            root_count / kGpuPaintArchiveRootDirectoryPageSize +
            (root_count % kGpuPaintArchiveRootDirectoryPageSize != 0u));
        GpuPaintPageSemanticChunkTreeBuilder semantic_builder;
        if (!semantic_builder.begin_default(
                root_count, static_cast<uint32_t>(default_state)) ||
            stop_requested())
            return {};
        archive->page_semantic_tree = semantic_builder.finish();
        require(archive->page_semantic_tree != nullptr &&
            archive->page_semantic_tree->valid());
        source->m_page_semantic_tree = archive->page_semantic_tree;
        source->m_implicit_default = true;
        archive->canonical_source = source;
        archive->canonical_origin_token = std::make_shared<const uint8_t>(0u);
        source->m_origin_token = archive->canonical_origin_token;
        archive->retained_metadata_bytes =
            archive_metadata_bytes(*archive);
        source->m_created_archive = archive;
        return archive;
    } catch (...) {
        return {};
    }
}

uint64_t CanonicalPageSource::retained_bytes() const noexcept
{
    const auto add = [](uint64_t lhs, uint64_t rhs) {
        return rhs > std::numeric_limits<uint64_t>::max() - lhs ?
            std::numeric_limits<uint64_t>::max() : lhs + rhs;
    };
    const auto multiply = [](uint64_t lhs, uint64_t rhs) {
        return lhs != 0u &&
                rhs > std::numeric_limits<uint64_t>::max() / lhs ?
            std::numeric_limits<uint64_t>::max() : lhs * rhs;
    };
    try {
        uint64_t bytes = sizeof(CanonicalPageSource);
        if (m_origin_token) bytes = add(bytes, 32u);
        bytes = add(bytes, multiply(m_roots.capacity(), sizeof(RootRange)));
        bytes = add(bytes,
                    multiply(m_mixed_bits.capacity(), sizeof(uint64_t)));
        bytes = add(bytes,
                    multiply(m_mixed_ranks.capacity(), sizeof(uint32_t)));
        // Do not take m_cache_mutex here: encode_block holds it while packing
        // a 4096-page block, and budget telemetry must never make publication
        // or Undo wait for cache work. Charge the bounded cache maximum.
        bytes = add(bytes, multiply(
            std::min<uint32_t>(m_block_count, cached_blocks),
            uint64_t(kGpuPaintArchivePagesPerBlock) *
                sizeof(GpuPaintArchivePage)));
        if (m_page_semantic_tree != nullptr)
            bytes = add(bytes,
                m_page_semantic_tree->retained_bytes());
        return bytes;
    } catch (...) {
        return std::numeric_limits<uint64_t>::max();
    }
}

bool CanonicalPageSource::matches_archive(const GpuPaintWorkingPageArchive& archive) const noexcept
{
    const auto original = m_created_archive.lock();
    const bool exact_origin = original.get() == &archive;
    const bool token_derivative = m_origin_token != nullptr &&
        archive.cold_canonical_origin_token == m_origin_token;
    const bool cold_shape = archive.cold_blocks.size() == archive.blocks.size() &&
        std::none_of(archive.blocks.begin(), archive.blocks.end(),
            [](const auto& block) { return block != nullptr; });
    return (exact_origin || (token_derivative && cold_shape)) &&
        archive.canonical_source.get() == this &&
        archive.source_root_count == m_source_root_count &&
        archive.source_page_capacity == m_source_page_capacity &&
        archive.blocks.size() == m_block_count &&
        archive.roots.size() == m_roots.size() &&
        archive.page_semantic_tree.get() == m_page_semantic_tree.get();
}

bool CanonicalPageSource::matches_implicit_default(
    uint32_t root_count, SurfacePaintState default_state,
    const GpuPaintPageSemanticIdentityV2& semantic_identity) const noexcept
{
    if (!m_implicit_default || m_receipt.valid() || root_count == 0u ||
        !surface_paint_hierarchy_state_is_valid(default_state) ||
        m_source_page_capacity == 0u || m_source_root_count != root_count ||
        m_default_state != static_cast<uint32_t>(default_state) ||
        m_page_count != 0u || m_block_count != 0u || !m_roots.empty() ||
        !m_mixed_bits.empty() || !m_mixed_ranks.empty() ||
        m_page_semantic_tree == nullptr ||
        !m_page_semantic_tree->valid() ||
        m_page_semantic_tree->identity != semantic_identity)
        return false;

    const auto origin = m_created_archive.lock();
    return origin == nullptr ||
        (matches_archive(*origin) && origin->revision == 1u &&
         origin->roots.empty() && origin->blocks.empty() &&
         origin->canonical_live_blocks.empty() &&
         origin->canonical_replaced_roots.empty() &&
         origin->block_root_references.empty() &&
         origin->root_block_reference_histogram.empty() &&
         origin->max_root_block_references == 0u &&
         origin->page_semantic_tree.get() == m_page_semantic_tree.get());
}

uint32_t CanonicalPageSource::mixed_rank(size_t node) const
{
    require(node <= m_receipt.snapshot().nodes.size());
    const size_t word = node / 64u;
    const uint32_t bit = static_cast<uint32_t>(node & 63u);
    if (bit == 0u) return m_mixed_ranks[word];
    return m_mixed_ranks[word] + bit_count(m_mixed_bits[word] & ((uint64_t{1} << bit) - 1u));
}

size_t CanonicalPageSource::select_mixed(uint32_t page) const
{
    require(page < m_page_count);
    const auto end = std::upper_bound(m_mixed_ranks.begin(), m_mixed_ranks.end(), page);
    require(end != m_mixed_ranks.begin());
    const size_t word = static_cast<size_t>(end - m_mixed_ranks.begin() - 1u);
    require(word < m_mixed_bits.size());
    uint64_t bits = m_mixed_bits[word];
    for (uint32_t skip = page - m_mixed_ranks[word]; skip != 0u; --skip) bits &= bits - 1u;
    require(bits != 0u);
    uint32_t bit = 0u;
    while ((bits & 1u) == 0u) { bits >>= 1u; ++bit; }
    return word * 64u + bit;
}

size_t CanonicalPageSource::level_begin(const RootRange& root, uint16_t level) const
{
    const auto& nodes = m_receipt.snapshot().nodes;
    size_t lo = root.begin, hi = root.end;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        if (nodes[mid].key.level < level) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}

void CanonicalPageSource::encode_block(uint32_t block, GpuPaintWorkingPageArchive::Block& output) const
{
    require(block < m_block_count);
    const uint32_t first_page = block * kGpuPaintArchivePagesPerBlock;
    const uint32_t count = std::min(kGpuPaintArchivePagesPerBlock, m_page_count - first_page);
    output.resize(count);
    encode_pages(first_page, count, output.data());
}

// The next level is sorted by final ordinal, then by parent path. A span may
// begin midway through a level. Seek each stream to the first eligible parent
// at or beyond its start key and advance only on active ordinals.
static size_t canonical_child_lower_bound(const SurfacePaintHierarchyNodes& nodes,
    size_t begin, size_t end, const SurfacePaintCellKey& parent, uint32_t ordinal)
{
    SurfacePaintCellKey key;
    require(surface_paint_child_cell_key(parent, static_cast<SurfacePaintChild>(ordinal), key));
    while (begin < end) {
        const size_t mid = begin + (end - begin) / 2u;
        if (nodes[mid].key < key) begin = mid + 1u;
        else end = mid;
    }
    return begin;
}

void CanonicalPageSource::encode_pages(uint32_t first_page, uint32_t count, GpuPaintArchivePage* output, uint64_t* lookup_ns) const
{
    require(output && count && first_page < m_page_count && count <= m_page_count - first_page);
    const auto& nodes = m_receipt.snapshot().nodes;
    size_t node_index = select_mixed(first_page);
    auto parent = nodes.begin() + static_cast<std::ptrdiff_t>(node_index);
    auto range = m_roots.end();
    uint16_t current_level = UINT16_MAX;
    uint32_t current_facet = invalid;
    std::array<SurfacePaintHierarchyNodes::const_iterator, 4u> children;
    std::array<size_t, 4u> child_indices{};
    for (uint32_t offset = 0u; offset < count; ++offset) {
        require(parent != nodes.end() && parent->kind == SurfacePaintHierarchyNodeKind::Mixed);
        if (parent->key.facet_id != current_facet || parent->key.level != current_level) {
            using Clock = std::chrono::steady_clock;
            const auto started = lookup_ns ? Clock::now() : Clock::time_point{};
            if (parent->key.facet_id != current_facet) {
                range = std::upper_bound(m_roots.begin(), m_roots.end(), node_index,
                    [](size_t index, const RootRange& root) { return index < root.begin; });
                require(range != m_roots.begin());
                --range;
                require(node_index >= range->begin && node_index < range->end);
            }
            current_facet = parent->key.facet_id;
            current_level = parent->key.level;
            require(current_level < kSurfacePaintMaxLevel);
            const size_t next = level_begin(*range, current_level + 1u);
            const size_t next_end = level_begin(*range, current_level + 2u);
            for (uint32_t c = 0u; c < 4u; ++c) {
                child_indices[c] = canonical_child_lower_bound(nodes, next, next_end, parent->key, c);
                children[c] = nodes.begin() + static_cast<std::ptrdiff_t>(child_indices[c]);
            }
            if (lookup_ns) *lookup_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                Clock::now() - started).count());
        }
        auto& page = output[offset];
        const uint32_t arity = surface_paint_subdivision_child_count(parent->subdivision);
        for (uint32_t c = arity; c < 4u; ++c)
            std::copy(kGpuPaintInactiveArchiveNode.begin(), kGpuPaintInactiveArchiveNode.end(), page.begin() + 4u*c);
        for (uint32_t c = 0u; c < arity; ++c) {
            require(child_indices[c] < nodes.size());
            const auto& node = *children[c];
            SurfacePaintCellKey expected;
            require(surface_paint_child_cell_key(parent->key, static_cast<SurfacePaintChild>(c), expected) &&
                    expected == node.key);
            GpuPaintArchiveNode child;
            if (node.kind == SurfacePaintHierarchyNodeKind::Mixed) {
                const uint32_t ordinal = mixed_rank(child_indices[c]);
                require(ordinal < m_page_count);
                child = {255u, gpu_paint_sparse_mixed_tag(node.subdivision), m_source_page_capacity + ordinal, 1u};
            } else child = uniform_node(node.state);
            std::copy(child.begin(), child.end(), page.begin() + c * 4u);
            ++children[c]; ++child_indices[c];
        }
        page[16] = invalid; page[17] = 1u; page[18] = 3u; page[19] = 0u;
        if (offset + 1u != count) {
            // Adjacent Mixed nodes normally need only a few forward steps.
            // Skip a large uniform tail (e.g. the last level of one enormous
            // facet) through the rank directory instead of scanning that tail
            // each time a requested block crosses the facet boundary.
            uint32_t skipped = 0u;
            do { ++parent; ++node_index; ++skipped; }
            while (parent != nodes.end() && parent->kind != SurfacePaintHierarchyNodeKind::Mixed && skipped < 64u);
            if (parent == nodes.end() || parent->kind != SurfacePaintHierarchyNodeKind::Mixed) {
                node_index = select_mixed(first_page + offset + 1u);
                parent = nodes.begin() + static_cast<std::ptrdiff_t>(node_index);
            }
        }
    }
}

std::shared_ptr<const GpuPaintWorkingPageArchive::Block> CanonicalPageSource::load_block(uint32_t block) const
{
    if (block >= m_block_count) return {};
    // The shared owner outlives this lock, including if another block evicts
    // its cache entry during a recursive archive prepare on another thread.
    std::lock_guard<std::mutex> lock(m_cache_mutex);
    for (const auto& item : m_cache) if (item.id == block) return item.payload;
    try {
        const uint32_t count = std::min(kGpuPaintArchivePagesPerBlock,
            m_page_count - block * kGpuPaintArchivePagesPerBlock);
        // Consumers retain immutable shared blocks outside this mutex. Only
        // an exclusively owned slot can be recycled. Prefer full capacity even
        // when the ring points at the short tail block; steady streaming then
        // needs no new payload allocation under a reduced host ledger limit.
        const auto memory = surface_paint_host_memory().stats();
        const uint64_t allocation_bytes = uint64_t(count) * sizeof(GpuPaintArchivePage) + 32u;
        const bool recycle = m_cache[m_next_cache_slot].payload ||
            memory.used_bytes > memory.limit_bytes ||
            allocation_bytes > memory.limit_bytes - memory.used_bytes;
        for (uint32_t n = 0u; recycle && n < cached_blocks; ++n) {
            const uint32_t index = (m_next_cache_slot + n) % cached_blocks;
            auto& reusable = m_cache[index];
            if (reusable.payload.use_count() != 1 || reusable.payload->capacity() < count)
                continue;
            reusable.id = invalid; // Never expose a partially encoded block.
            encode_block(block, *reusable.payload);
            reusable.id = block;
            m_next_cache_slot = (index + 1u) % cached_blocks;
            return reusable.payload;
        }
        auto& slot = m_cache[m_next_cache_slot];
        slot = {}; // retire the previous cached allocation before growing
        auto payload = std::make_shared<GpuPaintWorkingPageArchive::Block>();
        encode_block(block, *payload);
        slot = {block, payload};
        m_next_cache_slot = (m_next_cache_slot + 1u) % cached_blocks;
        return payload;
    } catch (...) { return {}; }
}

GpuPaintCanonicalCompactStatus GpuPaintArchiveReadCursor::append_canonical_compact_root(
    const GpuPaintArchiveRoot& root, SurfacePaintHostVector<uint32_t>& words,
    size_t word_limit, uint32_t& token, uint32_t& max_material,
    const std::atomic<bool>& cancelled, const char*& failure_reason) noexcept
{
    using Status = GpuPaintCanonicalCompactStatus;
    constexpr uint32_t branch_bit = kGpuPaintCompactBranchBit;
    const auto* source = m_archive.canonical_source.get();
    if (!source || !source->m_receipt.valid() ||
        (root.node[1] & 7u) != 3u ||
        m_archive.source_root_count != source->m_source_root_count ||
        m_archive.source_page_capacity != source->m_source_page_capacity)
        return Status::NotApplicable;

    const size_t original_size = words.size();
    const auto fail = [&](const char* reason) {
        words.resize(original_size);
        failure_reason = reason;
        ++m_stats.canonical_compact_failed_roots;
        return Status::Failed;
    };
    try {
        const auto& nodes = source->m_receipt.snapshot().nodes;
        const auto range = std::lower_bound(source->m_roots.begin(), source->m_roots.end(),
            root.facet, [&](const CanonicalPageSource::RootRange& value, uint32_t facet) {
                return nodes[value.begin].key.facet_id < facet;
            });
        if (range == source->m_roots.end() ||
            nodes[range->begin].key.facet_id != root.facet || range->page_count == 0u ||
            root.node[2] != source->m_source_page_capacity + range->first_page ||
            gpu_paint_sparse_logical_tag(root.node[1]) != gpu_paint_sparse_mixed_tag(nodes[range->begin].subdivision))
            return Status::NotApplicable;

        // A canonical address can be reused by a newer materialized/cold
        // payload. Do not bypass either provider, even if its generation or
        // root digest is different from the immutable canonical origin.
        const uint32_t first_block = range->first_page / kGpuPaintArchivePagesPerBlock;
        const uint32_t last_block = (range->first_page + range->page_count - 1u) /
            kGpuPaintArchivePagesPerBlock;
        for (uint32_t block = first_block; block <= last_block; ++block) {
            if (block >= m_archive.blocks.size() ||
                m_archive.blocks[block] ||
                (block < m_archive.cold_blocks.size() && m_archive.cold_blocks[block]) ||
                !m_archive.has_block(block))
                return Status::NotApplicable;
        }
        if (root.node[0] != uint32_t(SurfacePaintState::Invalid) || root.node[3] != 1u ||
            !root.logical_digest.valid() || !root.blocks ||
            root.blocks->size() != size_t(last_block - first_block + 1u) ||
            root.logical_digest.explicit_node_count != range->end - range->begin ||
            nodes[range->begin].key != surface_paint_root_cell_key(root.facet))
            return fail("canonical_compact_root_evidence");
        for (uint32_t block = first_block; block <= last_block; ++block) {
            const auto& evidence = (*root.blocks)[block - first_block];
            const uint32_t begin = std::max(range->first_page, block * kGpuPaintArchivePagesPerBlock);
            const uint32_t end = std::min(range->first_page + range->page_count,
                (block + 1u) * kGpuPaintArchivePagesPerBlock);
            if (evidence.block != block || evidence.page_visits != end - begin)
                return fail("canonical_compact_block_evidence");
        }
        if (cancelled.load(std::memory_order_relaxed)) return fail("cancelled");
        const uint64_t extra_words = uint64_t(range->page_count) * 4u;
        if ((original_size & 3u) != 0u || original_size > word_limit ||
            word_limit > words.capacity() || extra_words > word_limit - original_size ||
            uint64_t(original_size / 4u) + range->page_count > branch_bit)
            return fail("physical_count_mismatch");

        // Canonical rank already provides a bounded-memory relocation: group
        // indices within this root are [first_page, first_page + page_count).
        // Write those groups in canonical level order, without an 80-byte Page
        // encoder window or a model-sized node-to-token lookup table.
        words.resize(original_size + size_t(extra_words));
        const uint32_t base_group = uint32_t(original_size / 4u);
        uint32_t material = max_material;
        uint32_t written_groups = 0u;
        size_t level_begin = range->begin;
        for (uint16_t level = 0u; level <= kSurfacePaintMaxLevel; ++level) {
            const size_t next_begin = source->level_begin(*range, uint16_t(level + 1u));
            const uint32_t first = source->mixed_rank(level_begin);
            const uint32_t count = source->mixed_rank(next_begin) - first;
            if (count == 0u) break;
            if (level >= kSurfacePaintMaxLevel) return fail("depth_limit");
            const size_t next_end = source->level_begin(*range, uint16_t(level + 2u));
            if (first != range->first_page + written_groups)
                return fail("canonical_compact_level_evidence");
            std::array<SurfacePaintHierarchyNodes::const_iterator, 4u> children;
            std::array<size_t, 4u> child_indices{};
            for (uint32_t child = 0u; child < 4u; ++child) {
                child_indices[child] = canonical_child_lower_bound(nodes, next_begin, next_end, {root.facet, level, 0u}, child);
                children[child] = nodes.begin() + static_cast<std::ptrdiff_t>(child_indices[child]);
            }
            uint32_t level_written = 0u;
            auto parent = nodes.begin() + static_cast<std::ptrdiff_t>(level_begin);
            const auto parent_end = nodes.begin() + static_cast<std::ptrdiff_t>(next_begin);
            for (; parent != parent_end; ++parent) {
                if (parent->kind != SurfacePaintHierarchyNodeKind::Mixed) continue;
                if ((written_groups & 4095u) == 0u &&
                    cancelled.load(std::memory_order_relaxed)) return fail("cancelled");
                if (level_written >= count || written_groups >= range->page_count ||
                    parent->state != SurfacePaintState::Invalid ||
                    parent->key.facet_id != root.facet || parent->key.level != level)
                    return fail("canonical_compact_parent_evidence");
                const auto arity = surface_paint_subdivision_child_count(parent->subdivision);
                for (uint32_t child = 0u; child < arity; ++child) {
                    if (child_indices[child] >= next_end) return fail("canonical_compact_child_evidence");
                    const auto& node = *children[child];
                    SurfacePaintCellKey expected;
                    if (!surface_paint_child_cell_key(parent->key, SurfacePaintChild(child), expected) ||
                        expected != node.key)
                        return fail("canonical_compact_child_evidence");
                    uint32_t child_token = UINT32_MAX;
                    if (node.kind == SurfacePaintHierarchyNodeKind::Mixed) {
                        const uint32_t ordinal = source->mixed_rank(child_indices[child]);
                        if (node.state != SurfacePaintState::Invalid ||
                            ordinal < range->first_page ||
                            ordinal - range->first_page >= range->page_count)
                            return fail("canonical_compact_child_range");
                        child_token = branch_bit | (base_group + ordinal - range->first_page);
                    } else if (node.kind == SurfacePaintHierarchyNodeKind::Uniform &&
                        surface_paint_hierarchy_state_is_valid(node.state) &&
                        uint32_t(node.state) <= kSurfacePaintMaterialCount) {
                        child_token = uint32_t(node.state);
                        material = std::max(material, child_token);
                    } else return fail("canonical_compact_material");
                    words[original_size + size_t(written_groups) * 4u + child] = child_token;
                    ++children[child];
                    ++child_indices[child];
                }
                gpu_paint_compact_pad_row(words.data() + original_size + size_t(written_groups)*4u, parent->subdivision);
                ++level_written;
                ++written_groups;
            }
            if (level_written != count) return fail("canonical_compact_level_count");
            level_begin = next_begin;
        }
        if (written_groups != range->page_count) return fail("physical_count_mismatch");
        token = branch_bit | base_group;
        max_material = material;
        ++m_stats.canonical_compact_roots;
        m_stats.canonical_compact_groups += written_groups;
        return Status::Complete;
    } catch (...) {
        return fail("canonical_compact_structure");
    }
}

GpuPaintCanonicalCompactStatus GpuPaintArchiveReadCursor::emit_canonical_compact_root(
    const GpuPaintArchiveRoot& root, std::array<uint32_t,4>* rows,
    uint32_t group_count, uint32_t base_group, uint32_t& token, uint32_t& max_material,
    const std::atomic<bool>& cancelled, const char*& failure_reason) noexcept
{
    constexpr bool rolling_rank=true, fused_validation=true, scan_mixed_bits=true;
    using Status = GpuPaintCanonicalCompactStatus;
    constexpr uint32_t branch_bit = kGpuPaintCompactBranchBit;
    const auto* source = m_archive.canonical_source.get();
    if (!source || !source->m_receipt.valid() ||
        (root.node[1] & 7u) != 3u ||
        m_archive.source_root_count != source->m_source_root_count ||
        m_archive.source_page_capacity != source->m_source_page_capacity)
        return Status::NotApplicable;

    const auto fail = [&](const char* reason) {
        failure_reason = reason;
        ++m_stats.canonical_compact_failed_roots;
        return Status::Failed;
    };
    try {
        const auto& nodes = source->m_receipt.snapshot().nodes;
        const auto range = std::lower_bound(source->m_roots.begin(), source->m_roots.end(),
            root.facet, [&](const CanonicalPageSource::RootRange& value, uint32_t facet) {
                return nodes[value.begin].key.facet_id < facet;
            });
        if (range == source->m_roots.end() ||
            nodes[range->begin].key.facet_id != root.facet || range->page_count == 0u ||
            root.node[2] != source->m_source_page_capacity + range->first_page ||
            gpu_paint_sparse_logical_tag(root.node[1]) != gpu_paint_sparse_mixed_tag(nodes[range->begin].subdivision))
            return Status::NotApplicable;

        // A canonical address can be reused by a newer materialized/cold
        // payload. Do not bypass either provider, even if its generation or
        // root digest is different from the immutable canonical origin.
        const uint32_t first_block = range->first_page / kGpuPaintArchivePagesPerBlock;
        const uint32_t last_block = (range->first_page + range->page_count - 1u) /
            kGpuPaintArchivePagesPerBlock;
        for (uint32_t block = first_block; block <= last_block; ++block) {
            if (block >= m_archive.blocks.size() ||
                m_archive.blocks[block] ||
                (block < m_archive.cold_blocks.size() && m_archive.cold_blocks[block]) ||
                !m_archive.has_block(block))
                return Status::NotApplicable;
        }
        if (root.node[0] != uint32_t(SurfacePaintState::Invalid) || root.node[3] != 1u ||
            !root.logical_digest.valid() || !root.blocks ||
            root.blocks->size() != size_t(last_block - first_block + 1u) ||
            root.logical_digest.explicit_node_count != range->end - range->begin ||
            nodes[range->begin].key != surface_paint_root_cell_key(root.facet))
            return fail("canonical_compact_root_evidence");
        for (uint32_t block = first_block; block <= last_block; ++block) {
            const auto& evidence = (*root.blocks)[block - first_block];
            const uint32_t begin = std::max(range->first_page, block * kGpuPaintArchivePagesPerBlock);
            const uint32_t end = std::min(range->first_page + range->page_count,
                (block + 1u) * kGpuPaintArchivePagesPerBlock);
            if (evidence.block != block || evidence.page_visits != end - begin)
                return fail("canonical_compact_block_evidence");
        }
        if (cancelled.load(std::memory_order_relaxed)) return fail("cancelled");
        if (!rows || group_count != range->page_count ||
            uint64_t(base_group) + group_count > branch_bit)
            return fail("physical_count_mismatch");

        uint32_t material = max_material;
        uint32_t written_groups = 0u;
        size_t level_begin = range->begin;
        for (uint16_t level = 0u; level <= kSurfacePaintMaxLevel; ++level) {
            const size_t next_begin = source->level_begin(*range, uint16_t(level + 1u));
            const uint32_t first = source->mixed_rank(level_begin);
            const uint32_t count = source->mixed_rank(next_begin) - first;
            if (count == 0u) break;
            if (level >= kSurfacePaintMaxLevel) return fail("depth_limit");
            const size_t next_end = source->level_begin(*range, uint16_t(level + 2u));
            if (first != range->first_page + written_groups)
                return fail("canonical_compact_level_evidence");
            std::array<SurfacePaintHierarchyNodes::const_iterator, 4u> children;
            std::array<size_t, 4u> child_indices{};
            std::array<uint32_t, 4u> rolling{};
            for (uint32_t child = 0u; child < 4u; ++child) {
                child_indices[child] = canonical_child_lower_bound(nodes, next_begin, next_end, {root.facet, level, 0u}, child);
                if (rolling_rank) rolling[child] = source->mixed_rank(child_indices[child]);
                children[child] = nodes.begin() + static_cast<std::ptrdiff_t>(child_indices[child]);
            }
            uint32_t level_written = 0u;
            const auto emit_parent = [&](size_t index) -> const char* {
                const auto parent = nodes.begin() + static_cast<std::ptrdiff_t>(index);
                if (parent->kind != SurfacePaintHierarchyNodeKind::Mixed) return
                    scan_mixed_bits ? "canonical_compact_mixed_bit" : nullptr;
                if ((written_groups & 4095u) == 0u &&
                    cancelled.load(std::memory_order_relaxed)) return "cancelled";
                if (level_written >= count || written_groups >= range->page_count ||
                    parent->state != SurfacePaintState::Invalid ||
                    parent->key.facet_id != root.facet || parent->key.level != level)
                    return "canonical_compact_parent_evidence";
                const unsigned path_shift = 2u * level; // level < kSurfacePaintMaxLevel above
                if (fused_validation && (parent->key.child_path >> path_shift) != 0u)
                    return "canonical_compact_parent_key";
                const auto arity = surface_paint_subdivision_child_count(parent->subdivision);
                for (uint32_t child = 0u; child < arity; ++child) {
                    if (child_indices[child] >= next_end) return "canonical_compact_child_evidence";
                    const auto& node = *children[child];
                    if (fused_validation) {
                        if (node.key.facet_id != root.facet || node.key.level != level + 1u ||
                            node.key.child_path != (parent->key.child_path | (uint64_t(child) << path_shift)))
                            return "canonical_compact_child_evidence";
                    } else {
                        SurfacePaintCellKey expected;
                        if (!surface_paint_child_cell_key(parent->key, SurfacePaintChild(child), expected) ||
                            expected != node.key)
                            return "canonical_compact_child_evidence";
                    }
                    uint32_t child_token = UINT32_MAX;
                    if (node.kind == SurfacePaintHierarchyNodeKind::Mixed) {
                        const uint32_t ordinal = rolling_rank ? rolling[child]++ : source->mixed_rank(child_indices[child]);
                        if (node.state != SurfacePaintState::Invalid ||
                            ordinal < range->first_page ||
                            ordinal - range->first_page >= range->page_count)
                            return "canonical_compact_child_range";
                        child_token = branch_bit | (base_group + ordinal - range->first_page);
                    } else if (node.kind == SurfacePaintHierarchyNodeKind::Uniform &&
                        (fused_validation ? surface_paint_state_code_is_valid(uint32_t(node.state)) :
                        (surface_paint_hierarchy_state_is_valid(node.state) && uint32_t(node.state) <= kSurfacePaintMaterialCount))) {
                        child_token = uint32_t(node.state);
                        material = std::max(material, child_token);
                    } else return "canonical_compact_material";
                    rows[written_groups][child] = child_token;
                    ++children[child];
                    ++child_indices[child];
                }
                gpu_paint_compact_pad_row(rows[written_groups].data(), parent->subdivision);
                ++level_written;
                ++written_groups;
                return nullptr;
            };
            if (scan_mixed_bits) {
                // Each sibling stream is validated against exact immutable keys and kind.
                // The source rank bitmap allows skipping uniform parent entries entirely.
                for (size_t word = level_begin/64; word <= (next_begin-1)/64; ++word) {
                    uint64_t bits = source->m_mixed_bits[word];
                    if (word == level_begin/64) bits &= ~uint64_t{0} << (level_begin%64);
                    if (word == (next_begin-1)/64 && next_begin%64)
                        bits &= (uint64_t{1} << (next_begin%64))-1u;
                    while(bits) {
                        unsigned bit=0;
#if defined(_MSC_VER)
                        unsigned long position=0;
                        _BitScanForward64(&position,bits);bit=unsigned(position);
#else
                        bit=unsigned(__builtin_ctzll(bits));
#endif
                        if (const auto reason = emit_parent(word*64+bit)) return fail(reason);
                        bits &= bits-1;
                    }
                }
            } else {
                for (size_t index=level_begin; index<next_begin; ++index)
                    if (const auto reason=emit_parent(index)) return fail(reason);
            }
            if (rolling_rank) for (uint32_t c=0;c<4;++c)
                if (rolling[c]!=source->mixed_rank(child_indices[c])) return fail("canonical_compact_rank_evidence");
            if (level_written != count) return fail("canonical_compact_level_count");
            level_begin = next_begin;
        }
        if (written_groups != range->page_count) return fail("physical_count_mismatch");
        token = branch_bit | base_group;
        max_material = material;
        ++m_stats.canonical_compact_roots;
        m_stats.canonical_compact_groups += written_groups;
        return Status::Complete;
    } catch (...) {
        return fail("canonical_compact_structure");
    }
}


struct GpuPaintArchivePrepareReadCache::Entry {
    enum class State : uint8_t { Empty, Ready, Failed };
    std::shared_ptr<const GpuPaintColdArchiveBlock> cold;
    std::shared_ptr<const CanonicalPageSource> canonical;
    uint32_t canonical_block = UINT32_MAX;
    GpuPaintWorkingPageArchive::Block payload;
    std::mutex mutex;
    std::atomic<State> state{State::Empty};
    bool memory_denied = false, allocation_failed = false;
    SurfacePaintHostMemoryRejection memory_rejection;
    uint64_t elapsed_us = 0u;
};

std::shared_ptr<GpuPaintArchivePrepareReadCache>
GpuPaintArchivePrepareReadCache::try_create(const GpuPaintWorkingPageArchive& archive) noexcept
{
    // A nested producer must retain its existing serial/private-quota route.
    if (surface_paint_host_memory_scope() || !archive.has_deferred_blocks() ||
        archive.blocks.size() > UINT32_MAX) return {};
    const uint64_t rejections_before = surface_paint_host_memory_thread_rejections();
    try {
        SurfacePaintHostMemoryScope admission(max_prepare_bytes);
        auto arena = surface_paint_host_shared<GpuPaintArchivePrepareReadCache>();
        {
            SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Directory> deferred;
            size_t deferred_count = 0u;
            for (uint32_t block = 0u; block < archive.blocks.size(); ++block)
                if (!archive.blocks[block] && archive.has_block(block)) ++deferred_count;
            if (deferred_count == 0u) return {};
            arena->m_slots.assign(archive.blocks.size(), nullptr);
            deferred.reserve(deferred_count);
            arena->m_entries.reserve(deferred_count);
            for (uint32_t block = 0u; block < archive.blocks.size(); ++block)
                if (!archive.blocks[block] && archive.has_block(block)) deferred.push_back(block);
            const std::shared_ptr<const GpuPaintColdArchiveBlock> no_cold;
            const auto cold_at = [&](uint32_t block) -> const std::shared_ptr<const GpuPaintColdArchiveBlock>& {
                return block < archive.cold_blocks.size() ? archive.cold_blocks[block] : no_cold;
            };
            std::sort(deferred.begin(), deferred.end(), [&](uint32_t lhs, uint32_t rhs) {
                const auto& left = cold_at(lhs);
                const auto& right = cold_at(rhs);
                if (bool(left) != bool(right)) return bool(left);
                if (left) {
                    if (left.owner_before(right)) return true;
                    if (right.owner_before(left)) return false;
                    if (left.get() != right.get())
                        return std::less<const GpuPaintColdArchiveBlock*>{}(left.get(), right.get());
                }
                return lhs < rhs;
            });
            Entry* preceding = nullptr;
            for (uint32_t block : deferred) {
                const auto& cold = cold_at(block);
                const bool same_cold = preceding && cold && preceding->cold &&
                    cold.get() == preceding->cold.get() && !cold.owner_before(preceding->cold) &&
                    !preceding->cold.owner_before(cold);
                if (!same_cold) {
                    auto entry = surface_paint_host_shared<Entry>();
                    if (cold) {
                        if (cold->page_count() == 0u || cold->page_count() > kGpuPaintArchivePagesPerBlock) return {};
                        entry->cold = cold;
                    } else {
                        if (!archive.canonical_source || block >= archive.canonical_source->block_count()) return {};
                        entry->canonical = archive.canonical_source;
                        entry->canonical_block = block;
                    }
                    // Admit the complete fill capacity for EVERY unique key
                    // before any I/O/encoding; later reads cannot grow payloads.
                    entry->payload.reserve(kGpuPaintArchivePagesPerBlock);
                    preceding = entry.get();
                    arena->m_entries.push_back(std::move(entry));
                }
                arena->m_slots[block] = preceding;
            }
        } // Temporary sort directory leaves before retained-byte observation.
        if (!admission.valid) return {};
        arena->m_retained_bytes = admission.used_bytes;
        admission.close(); // Global ledger owns every capacity after publication.
        return arena;
    } catch (...) {
        // This is optional admission, not an I/O/semantic attempt. Serial
        // fallback must not inherit this arena's otherwise real quota refusal.
        surface_paint_host_memory_thread_rejections() = rejections_before;
        return {};
    }
}

GpuPaintArchivePrepareReadCache::Entry* GpuPaintArchivePrepareReadCache::find_entry(
    const GpuPaintWorkingPageArchive& archive, uint32_t block) const noexcept
{
    if (block >= archive.blocks.size() || block >= m_slots.size() || archive.blocks[block]) return nullptr;
    Entry* entry = m_slots[block];
    if (!entry) return nullptr;
    const auto* cold = block < archive.cold_blocks.size() ? &archive.cold_blocks[block] : nullptr;
    if (entry->cold) {
        return cold && *cold && cold->get() == entry->cold.get() &&
            !cold->owner_before(entry->cold) && !entry->cold.owner_before(*cold) ? entry : nullptr;
    }
    const auto& canonical = archive.canonical_source;
    return (!cold || !*cold) && canonical && entry->canonical && archive.has_block(block) &&
        entry->canonical_block == block && canonical.get() == entry->canonical.get() &&
        !canonical.owner_before(entry->canonical) && !entry->canonical.owner_before(canonical) ? entry : nullptr;
}

bool GpuPaintArchivePrepareReadCache::can_read(
    const GpuPaintWorkingPageArchive& archive, uint32_t block) const noexcept
{
    return find_entry(archive, block) != nullptr;
}

bool GpuPaintArchivePrepareReadCache::covers(const GpuPaintWorkingPageArchive& archive) const noexcept
{
    if (archive.blocks.size() > UINT32_MAX) return false;
    for (uint32_t block = 0u; block < archive.blocks.size(); ++block)
        if (!archive.blocks[block] && archive.has_block(block) && !can_read(archive, block)) return false;
    return true;
}

GpuPaintArchivePrepareReadCache::ReadResult GpuPaintArchivePrepareReadCache::read_page(
    const GpuPaintWorkingPageArchive& archive, uint32_t block, uint32_t offset,
    GpuPaintArchivePage& output) noexcept
{
    ReadResult result;
    Entry* entry = find_entry(archive, block);
    if (!entry) return result;
    result.cold = bool(entry->cold);
    auto state = entry->state.load(std::memory_order_acquire);
    if (state == Entry::State::Empty) {
        try {
            std::lock_guard<std::mutex> lock(entry->mutex);
            state = entry->state.load(std::memory_order_acquire);
            if (state == Entry::State::Empty) {
                result.fresh = true;
                const auto started = std::chrono::steady_clock::now();
                const auto rejections_before = surface_paint_host_memory_thread_rejections();
                bool filled = false;
                try {
                    if (entry->cold) filled = entry->cold->read_block(entry->payload);
                    else {
                        entry->canonical->encode_block(entry->canonical_block, entry->payload);
                        filled = true;
                    }
                } catch (const SurfacePaintHostMemoryExceeded& error) {
                    entry->memory_denied = true; entry->memory_rejection = error.rejection;
                } catch (const SurfacePaintHostMemoryScopeExceeded& error) {
                    entry->memory_denied = true; entry->memory_rejection = error.rejection;
                }
                  catch (const std::bad_alloc&) { entry->allocation_failed = true; }
                  catch (...) {}
                // The cold provider's bool boundary retains its checksum/I/O
                // behavior; a swallowed ledger denial remains specifically known.
                if (!filled && surface_paint_host_memory_thread_rejections() != rejections_before)
                    entry->memory_denied = true;
                filled = filled && !entry->payload.empty() && entry->payload.size() <= kGpuPaintArchivePagesPerBlock;
                entry->elapsed_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - started).count());
                state = filled ? Entry::State::Ready : Entry::State::Failed;
                entry->state.store(state, std::memory_order_release);
            }
        } catch (...) { return result; }
    }
    result.payload_valid = state == Entry::State::Ready;
    result.memory_denied = entry->memory_denied;
    result.memory_rejection = entry->memory_rejection;
    result.allocation_failed = entry->allocation_failed;
    if (result.fresh) {
        result.elapsed_us = entry->elapsed_us;
        if (result.payload_valid) result.bytes = uint64_t(entry->payload.size()) * sizeof(GpuPaintArchivePage);
    }
    if (result.payload_valid && offset < entry->payload.size()) {
        output = entry->payload[offset];
        result.success = true;
    }
    return result;
}

uint32_t GpuPaintArchiveReadCursor::select_cache_blocks(uint32_t preferred,
    uint64_t additional_required_bytes) noexcept
{
    preferred = std::max(1u, std::min(preferred, compact_cached_blocks));
    const auto memory = surface_paint_host_memory().stats();
    const uint64_t available = memory.limit_bytes - std::min(memory.limit_bytes, memory.used_bytes);
    constexpr uint64_t block_bytes = uint64_t(kGpuPaintArchivePagesPerBlock) *
        sizeof(GpuPaintArchivePage) + 32u;
    for (uint32_t count = preferred; count != 0u; --count) {
        const uint64_t bytes = uint64_t(count) * block_bytes;
        if (additional_required_bytes > available || bytes > available - additional_required_bytes)
            continue;
        try {
            if (auto* scope = surface_paint_host_memory_scope())
                scope->check(bytes + additional_required_bytes);
            return count;
        } catch (const SurfacePaintHostMemoryScopeExceeded&) {}
    }
    // A single required block may still be denied by the real allocator. Never
    // imply that this observed policy choice acquired or relaxed any budget.
    return 1u;
}

void GpuPaintArchiveReadCursor::enable_cold_read_diagnostics() noexcept
{
    if (m_shared_reads) {
        // No per-consumer bitmap: each immutable arena key is filled once.
        m_stats.cold_read_diagnostics_complete = true;
        return;
    }
    if (!m_cold_read_seen.empty() || m_stats.cold_blocks != 0u) return;
    const size_t words = m_archive.cold_blocks.size() / 64u +
        (m_archive.cold_blocks.size() % 64u != 0u);
    if (words == 0u || words > (max_cold_diagnostic_bytes - 32u) / sizeof(uint64_t)) return;
    const uint64_t bytes = uint64_t(words) * sizeof(uint64_t) + 32u;
    const auto memory = surface_paint_host_memory().stats();
    if (bytes > memory.limit_bytes - std::min(memory.limit_bytes, memory.used_bytes)) return;
    const uint64_t rejections = surface_paint_host_memory_thread_rejections();
    try {
        if (auto* scope = surface_paint_host_memory_scope()) scope->check(bytes);
        m_cold_read_seen.resize(words, 0u);
        m_stats.cold_read_diagnostic_bytes = uint64_t(m_cold_read_seen.capacity()) * sizeof(uint64_t) + 32u;
        m_stats.cold_read_diagnostics_complete = true;
    } catch (...) {
        // Optional telemetry must not turn a later checksum/semantic rejection
        // into HostMemory. The failed allocator still recorded its real limit.
        surface_paint_host_memory_thread_rejections() = rejections;
    }
}

void GpuPaintArchiveReadCursor::reserve_private_cache()
{
    for (uint32_t i = 0; i < m_cache_blocks; ++i) {
        auto& payload = m_cache[i].payload;
        const auto previous = payload.capacity();
        payload.reserve(kGpuPaintArchivePagesPerBlock);
        if (payload.capacity() > previous) {
            m_cache_payload_bytes += (payload.capacity() - previous) * sizeof(GpuPaintArchivePage) +
                (previous == 0u ? 32u : 0u);
            if (previous == 0u) ++m_stats.cache_allocated_blocks;
            m_stats.cache_peak_bytes = std::max(m_stats.cache_peak_bytes, m_cache_payload_bytes);
        }
    }
}

bool GpuPaintArchiveReadCursor::read_query_page(uint32_t slot, GpuPaintArchivePage& output) noexcept
{
    m_read_memory_rejection.kind = SurfacePaintHostMemoryRejectionKind::None;
    m_read_allocation_failed = false;
    if (slot < m_archive.source_page_capacity) return false;
    const uint32_t local = slot - m_archive.source_page_capacity;
    const uint32_t block = local / kGpuPaintArchivePagesPerBlock;
    // Never consult an old canonical origin when a current provider overrides it.
    if ((block < m_archive.blocks.size() && m_archive.blocks[block]) ||
        (block < m_archive.cold_blocks.size() && m_archive.cold_blocks[block]))
        return read_page(slot, output);
    const auto* source = m_archive.canonical_source.get();
    if (!source || !m_archive.has_block(block) || local >= source->m_page_count ||
        m_archive.source_page_capacity != source->m_source_page_capacity) return false;
    try {
        GpuPaintArchivePage page{};
        source->encode_pages(local, 1u, &page);
        // This display-query boundary accepts printable labels only. Canonical
        // archive reads for structural projections may also carry Inherited.
        for (size_t offset = 0; offset < 16u; offset += 4u)
            require((page[offset+1u] & 7u) == 3u || surface_paint_state_code_is_valid(page[offset]));
        output = page;
        ++m_stats.direct_canonical_pages;
        return true;
    } catch (...) { ++m_stats.failed_blocks; return false; }
}

bool GpuPaintArchiveReadCursor::read_page(uint32_t slot, GpuPaintArchivePage& output) noexcept
{
    return read_projection_page(slot, output, UINT64_MAX);
}

bool GpuPaintArchiveReadCursor::read_projection_page(uint32_t slot, GpuPaintArchivePage& output,
    uint64_t encoded_blocks_at_root_start) noexcept
{
    m_read_memory_rejection.kind = SurfacePaintHostMemoryRejectionKind::None;
    m_read_allocation_failed = false;
    if (slot < m_archive.source_page_capacity) return false;
    const uint32_t local = slot - m_archive.source_page_capacity;
    const uint32_t block = local / kGpuPaintArchivePagesPerBlock;
    const uint32_t offset = local % kGpuPaintArchivePagesPerBlock;
    if (!m_archive.has_block(block)) return false;
    if (block < m_archive.blocks.size()) {
        const auto& payload = m_archive.blocks[block];
        if (!payload) {
            // Continue to a cold/canonical provider below.
        } else {
            if (offset >= payload->size()) return false;
            output = (*payload)[offset];
            ++m_stats.materialized_pages;
            return true;
        }
    }
    if (m_shared_reads) {
        const auto result = m_shared_reads->read_page(m_archive, block, offset, output);
        if (result.fresh) {
            ++m_stats.cache_misses;
            if (result.cold) m_stats.cold_read_us += result.elapsed_us;
            else m_stats.encode_us += result.elapsed_us;
            if (result.payload_valid) {
                if (result.cold) {
                    ++m_stats.cold_blocks;
                    m_stats.cold_read_bytes += result.bytes;
                    if (m_stats.cold_read_diagnostics_complete) {
                        ++m_stats.cold_unique_blocks;
                        m_stats.cold_unique_read_bytes += result.bytes;
                    }
                } else ++m_stats.encoded_blocks;
            }
        } else if (result.success) {
            ++m_stats.cached_pages;
            if (result.cold) ++m_stats.cold_cached_pages;
        }
        if (!result.payload_valid) {
            ++m_stats.failed_blocks;
            if (result.memory_denied) {
                ++m_stats.memory_denied_blocks;
                m_read_memory_rejection = result.memory_rejection;
                // The shared arena is admitted only without a producer scope.
                // A provider bool boundary may retain only the Host counter.
                if (m_read_memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::None)
                    m_read_memory_rejection = {SurfacePaintHostMemoryRejectionKind::HostBudget};
            }
            if (result.allocation_failed) {
                ++m_stats.allocation_failed_blocks; m_read_allocation_failed = true;
            }
        }
        return result.success;
    }
    const uint32_t bucket = cache_bucket(block);
    for (uint32_t index = m_cache_index[bucket]; index != 0u;
            index = m_cache[index - 1u].hash_next) {
        auto& entry = m_cache[index - 1u];
        if (entry.block == block) {
            if (offset >= entry.payload.size()) return false;
            entry.used = ++m_clock;
            output = entry.payload[offset];
            ++m_stats.cached_pages;
            if (entry.cold) ++m_stats.cold_cached_pages;
            return true;
        }
    }
    ++m_stats.cache_misses;
    const auto cold = block < m_archive.cold_blocks.size() ?
        m_archive.cold_blocks[block].get() : nullptr;
    // Canonical pages are ordered by level and child ordinal. Depth-first
    // projection of a wide tree can cycle through more blocks than the LRU
    // holds, expanding 4096 pages on almost every request. After filling one
    // window for this root, keep its hot blocks and seek only the missing page.
    // Resident overrides, shared arenas and LRU hits were resolved above.
    // Cold payloads must still pass their full-block checksum below.
    const uint32_t window = m_cache_growth_disabled ? m_stats.cache_allocated_blocks : m_cache_blocks;
    if (!cold && m_archive.canonical_source && encoded_blocks_at_root_start != UINT64_MAX &&
        m_stats.encoded_blocks - encoded_blocks_at_root_start >= window) {
        const auto started = std::chrono::steady_clock::now();
        try {
            // Same encoder as encode_block. Structural projection also permits
            // Inherited labels, unlike the display-only read_query_page path.
            GpuPaintArchivePage page;
            m_archive.canonical_source->encode_pages(local, 1u, &page);
            output = page;
            ++m_stats.direct_canonical_pages;
            m_stats.encode_us += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started).count());
            return true;
        } catch (const SurfacePaintHostMemoryExceeded& error) {
            ++m_stats.memory_denied_blocks; m_read_memory_rejection = error.rejection;
        } catch (const SurfacePaintHostMemoryScopeExceeded& error) {
            ++m_stats.memory_denied_blocks; m_read_memory_rejection = error.rejection;
        } catch (const std::bad_alloc&) {
            ++m_stats.allocation_failed_blocks; m_read_allocation_failed = true;
        } catch (...) {}
        ++m_stats.failed_blocks;
        return false;
    }
    uint32_t oldest_index = UINT32_MAX;
    for (uint32_t index = 0u; index < m_cache_blocks; ++index) {
        if (m_cache_growth_disabled && m_cache[index].payload.capacity() < kGpuPaintArchivePagesPerBlock)
            continue;
        if (oldest_index == UINT32_MAX || m_cache[index].used < m_cache[oldest_index].used)
            oldest_index = index;
    }
    if (oldest_index == UINT32_MAX) { ++m_stats.failed_blocks; return false; }
    auto* oldest = &m_cache[oldest_index];
    const uint64_t rejections = surface_paint_host_memory_thread_rejections();
    try {
        const uint64_t previous_capacity = oldest->payload.capacity();
        oldest->payload.reserve(kGpuPaintArchivePagesPerBlock);
        if (oldest->payload.capacity() > previous_capacity) {
            m_cache_payload_bytes += (oldest->payload.capacity() - previous_capacity) *
                sizeof(GpuPaintArchivePage) + (previous_capacity == 0u ? 32u : 0u);
            if (previous_capacity == 0u) ++m_stats.cache_allocated_blocks;
            m_stats.cache_peak_bytes = std::max(m_stats.cache_peak_bytes, m_cache_payload_bytes);
        }
    } catch (...) {
        bool memory_denied = false, allocation_failed = false;
        SurfacePaintHostMemoryRejection rejection;
        try { throw; }
        catch (const SurfacePaintHostMemoryExceeded& error) { memory_denied = true; rejection = error.rejection; }
        catch (const SurfacePaintHostMemoryScopeExceeded& error) { memory_denied = true; rejection = error.rejection; }
        catch (const std::bad_alloc&) { allocation_failed = true; }
        catch (...) {}
        uint32_t reusable = UINT32_MAX;
        for (uint32_t index = 0u; index < m_cache_blocks; ++index) {
            if (m_cache[index].payload.capacity() < kGpuPaintArchivePagesPerBlock) continue;
            if (reusable == UINT32_MAX || m_cache[index].used < m_cache[reusable].used) reusable = index;
        }
        if (reusable == UINT32_MAX) {
            m_read_memory_rejection = rejection;
            m_read_allocation_failed = allocation_failed;
            ++m_stats.failed_blocks;
            if (memory_denied) ++m_stats.memory_denied_blocks;
            if (allocation_failed) ++m_stats.allocation_failed_blocks;
            return false;
        }
        // An optional new slot failed admission. Reuse an already charged full
        // payload, retaining checksum verification and the required read path.
        oldest_index = reusable;
        oldest = &m_cache[oldest_index];
        m_cache_growth_disabled = true;
        ++m_stats.cache_admission_fallbacks;
        surface_paint_host_memory_thread_rejections() = rejections;
    }
    if (oldest->block != UINT32_MAX) {
        auto* link = &m_cache_index[cache_bucket(oldest->block)];
        while (*link != oldest_index + 1u)
            link = &m_cache[*link - 1u].hash_next;
        *link = oldest->hash_next;
        ++m_stats.cache_evictions;
    }
    // Both deferred providers fill this consumer's bounded private block.
    // Never expose an incomplete read or an unverified cold payload.
    oldest->block = UINT32_MAX;
    oldest->hash_next = 0u;
    oldest->used = 0u;
    oldest->cold = false;
    const auto started = std::chrono::steady_clock::now();
    bool encoded = false;
    try {
        if (cold) encoded = cold->read_block(oldest->payload);
        else if (m_archive.canonical_source) {
            m_archive.canonical_source->encode_block(block, oldest->payload);
            encoded = true;
        }
    } catch (const SurfacePaintHostMemoryExceeded& error) {
        ++m_stats.memory_denied_blocks; m_read_memory_rejection = error.rejection;
    } catch (const SurfacePaintHostMemoryScopeExceeded& error) {
        ++m_stats.memory_denied_blocks; m_read_memory_rejection = error.rejection;
    } catch (const std::bad_alloc&) {
        ++m_stats.allocation_failed_blocks; m_read_allocation_failed = true;
    }
      catch (...) {}
    const uint64_t elapsed = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started).count());
    if (cold) m_stats.cold_read_us += elapsed;
    else m_stats.encode_us += elapsed;
    if (!encoded) {
        ++m_stats.failed_blocks;
        return false;
    }
    oldest->block = block;
    oldest->used = ++m_clock;
    oldest->cold = cold != nullptr;
    oldest->hash_next = m_cache_index[bucket];
    m_cache_index[bucket] = oldest_index + 1u;
    if (cold) {
        ++m_stats.cold_blocks;
        const uint64_t bytes = uint64_t(oldest->payload.size()) * sizeof(GpuPaintArchivePage);
        m_stats.cold_read_bytes += bytes;
        if (m_stats.cold_read_diagnostics_complete) {
            const uint64_t mask = uint64_t{1u} << (block & 63u);
            auto& word = m_cold_read_seen[block / 64u];
            if (word & mask) {
                ++m_stats.cold_reload_blocks;
                m_stats.cold_reload_read_bytes += bytes;
            } else {
                word |= mask;
                ++m_stats.cold_unique_blocks;
                m_stats.cold_unique_read_bytes += bytes;
            }
        }
    }
    else ++m_stats.encoded_blocks;
    if (offset >= oldest->payload.size()) return false;
    output = oldest->payload[offset];
    return true;
}

} // namespace Slic3r::GUI
