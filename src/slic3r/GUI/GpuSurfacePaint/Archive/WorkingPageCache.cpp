#include "../Compute/ComputeBackend.hpp"
#include "WorkingPageCache.hpp"
#include "../Diagnostics/MemoryDiagnostics.hpp"
#include "../Working/PersistentHierarchyWorking.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

namespace Slic3r::GUI {
bool gpu_paint_page_draw_trace_enabled()
{
    static const bool enabled = [] {
        const char* value = std::getenv("CREALITY_GPU_PAINT_PAGE_DRAW_TRACE");
        return PaintProfiling::enabled() && (!value || std::strcmp(value, "0") != 0);
    }();
    return enabled;
}

namespace {
struct CacheCpuTimer {
    uint64_t& total;
    uint64_t started;
    explicit CacheCpuTimer(uint64_t& value) : total(value),
        started(gpu_paint_page_draw_trace_enabled() ? PaintProfiling::timestamp_us() : 0u) {}
    ~CacheCpuTimer() { if (started) total += PaintProfiling::timestamp_us() - started; }
};
constexpr uint32_t invalid = std::numeric_limits<uint32_t>::max();
constexpr uint32_t root_capacity_bucket = 65'536u;

uint32_t rounded_capacity(size_t required, uint32_t bucket, uint32_t limit)
{
    if (required == 0u) return 1u;
    if (required > limit) return 0u;
    const uint64_t rounded =
        (uint64_t(required) + bucket - 1u) / bucket * bucket;
    return static_cast<uint32_t>(std::min<uint64_t>(rounded, limit));
}

uint32_t archive_root_capacity(const GpuPaintWorkingPageArchive& archive)
{
    return rounded_capacity(archive.roots.size(), root_capacity_bucket,
        std::max(1u, archive.source_root_count));
}

uint32_t archive_block_directory_capacity(
    const GpuPaintWorkingPageArchive& archive)
{
    if (archive.blocks.size() > std::numeric_limits<uint32_t>::max())
        return 0u;
    return std::max<uint32_t>(
        1u, static_cast<uint32_t>(archive.blocks.size()));
}

uint32_t archive_cached_block_capacity(
    const GpuPaintWorkingPageArchive& archive, uint32_t requested)
{
    if (!archive.has_page_payload()) return 0u;
    const uint32_t available = static_cast<uint32_t>(std::min<size_t>(
        archive.blocks.size(), std::numeric_limits<uint32_t>::max()));
    return std::min(requested == 0u ?
            GpuPaintWorkingPageCache::capacity_blocks : requested,
        available);
}

uint32_t archive_draw_reserve(const GpuPaintWorkingPageArchive& archive,
                              uint32_t cached_blocks)
{
    if (archive.blocks.size() <= cached_blocks) return 0u;
    uint32_t result = archive.max_root_block_references;
    const bool exact_histogram = !archive.root_block_reference_histogram.empty() &&
        result < archive.root_block_reference_histogram.size() &&
        archive.root_block_reference_histogram[result] != 0u;
    if (!exact_histogram) {
        result = 0u;
        for (size_t root_index = 0u; root_index < archive.roots.size();
             ++root_index) {
            const auto& root = archive.roots[root_index];
            result = std::max(result, root.blocks ?
                static_cast<uint32_t>(root.blocks->size()) : 0u);
        }
    }
    return result;
}

bool archive_has_cold_page_backing(const GpuPaintWorkingPageArchive& archive)
{
    const size_t count = std::min(archive.blocks.size(), archive.cold_blocks.size());
    for (size_t index = 0u; index < count; ++index)
        if (!archive.blocks[index] && archive.cold_blocks[index])
            return true;
    return false;
}
} // namespace

void GpuPaintWorkingPageCache::release()
{
    if (abandoned) return;
    if ((texture != 0u || buffer != 0u) && owner_thread_bound &&
        owner_thread != std::this_thread::get_id()) {
        // GL deletion on a foreign thread/context is invalid. All production
        // owners are drained on the render thread; fail closed if that contract
        // is ever violated instead of deleting another context's names.
        failed = true;
        return;
    }
    // Extra display segments own independent GL names and are released before
    // the primary cache. They never participate in working/compute ownership.
    decltype(display_segments)().swap(display_segments);
    decltype(display_ranges)().swap(display_ranges);
    active_display_segment = 0u;
    deferred_seed_source = nullptr;
    if (buffer && gpu_paint_memory_trace_enabled()) {
        const GLenum completion = last_draw_fence ? ::Slic3r::GUI::paint_compute::ClientWaitSync(last_draw_fence, 0u, 0u) : 0u;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_cache_retire buffer_id=" << buffer
                << " logical_bytes=" << resident_bytes << " upload_staging_bytes=" << upload_staging_bytes()
                << " last_draw_observed=" << (last_draw_fence != nullptr)
                << " last_draw_pending=" << (completion == GL_TIMEOUT_EXPIRED)
                << " observation_failed=" << (completion == GL_WAIT_FAILED)
                << " delete_requested=1 driver_release_unmeasured=1";
        });
    }
    if (texture) ::Slic3r::GUI::paint_compute::DeleteTextures(1, &texture);
    gpu_paint_track_buffer_retirement(buffer);
    if (buffer) ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &buffer);
    if (last_draw_fence) ::Slic3r::GUI::paint_compute::DeleteSync(last_draw_fence);
    last_draw_fence = nullptr;
    decltype(upload_staging)().swap(upload_staging);
    texture = buffer = 0;
    resident_bytes = 0;
    root_capacity = block_directory_capacity = cached_block_capacity = 0u;
    archive.reset();
    invalidate_draw_plan();
    SlotList().swap(slots);
    SlotList().swap(block_slots);
    pinned.reset();
    owner_thread = {};
    owner_thread_bound = false;
    display_segment = false;
    cold_page_backing = false;
}

void GpuPaintWorkingPageCache::abandon_context() noexcept
{
    if (abandoned) return;
    abandoned = true;
    for (auto& segment : display_segments)
        if (segment) segment->abandon_context();
    decltype(display_segments)().swap(display_segments);
    decltype(display_ranges)().swap(display_ranges);
    active_display_segment = 0u;
    deferred_seed_source = nullptr;
    if (buffer) gpu_paint_track_buffer_retirement(buffer);
    // Texture names and sync objects belong to the destroyed context. Merely
    // forget them; deleting in a replacement context can target unrelated GL
    // objects that reused the same numeric names.
    buffer = texture = 0u;
    last_draw_fence = nullptr;
    decltype(upload_staging)().swap(upload_staging);
    archive.reset();
    invalidate_draw_plan();
    SlotList().swap(slots);
    SlotList().swap(block_slots);
    pinned.reset();
    owner_thread = {};
    owner_thread_bound = false;
    display_segment = false;
    cold_page_backing = false;
    resident_bytes = uploaded_bytes = eviction_count = 0u;
    draw_plan_hits = draw_plan_misses = 0u;
    timing = GpuPaintPageCacheTiming {};
    root_capacity = block_directory_capacity = cached_block_capacity = 0u;
    failed = true;
    last_pin_required_blocks = 0u;
    draw_reserve_blocks = 0u;
}

uint64_t GpuPaintWorkingPageCache::estimate_resident_bytes(
    const GpuPaintWorkingPageArchive& value,
    uint32_t block_capacity) noexcept
{
    const uint32_t roots = archive_root_capacity(value);
    const uint32_t block_directory =
        archive_block_directory_capacity(value);
    const uint32_t cached_blocks =
        archive_cached_block_capacity(value, block_capacity);
    if (roots == 0u || block_directory == 0u)
        return 0u;
    const uint64_t page_offset = value.source_root_count +
        uint64_t(roots) * 5u;
    const uint64_t words = page_offset + block_directory +
        uint64_t(cached_blocks) * kGpuPaintArchiveBlockWords;
    return words <= std::numeric_limits<uint64_t>::max() / 4u ?
        words * 4u : 0u;
}

bool GpuPaintWorkingPageCache::create(
    std::shared_ptr<const GpuPaintWorkingPageArchive> value,
    GLuint program, GLuint header_buffer, uint32_t block_capacity)
{
    uint64_t requested_bytes = 0u;
    GLint64 max_bytes = 0;
    GLint max_texels = 0;
    bool driver_limits_queried = false;
    const auto reject = [&](const char* reason, GLenum gl_error = GL_NO_ERROR,
                            const SurfacePaintHostMemoryRejection* memory = nullptr) {
        // Diagnostics must not change allocation failure or context ownership.
        try { PaintProfiling::log_info([&](auto& log) {
            const auto* source = value ? value.get() : archive.get();
            log << "phase=gpu_paint_page_cache_create result=rejected mode=fresh"
                << " reason=" << reason
                << " archive_revision=" << (source ? source->revision : 0u)
                << " archive_blocks=" << (source ? source->blocks.size() : 0u)
                << " archive_roots=" << (source ? source->roots.size() : 0u)
                << " max_root_blocks=" << (source ? source->max_root_block_references : 0u)
                << " requested_cache_blocks=" << block_capacity
                << " cache_blocks=" << cached_block_capacity
                << " draw_reserve_blocks=" << draw_reserve_blocks
                << " partial_root_limit_blocks=" << cached_block_capacity / 2u
                << " root_capacity=" << root_capacity
                << " directory_capacity=" << block_directory_capacity
                << " requested_bytes=" << requested_bytes
                << " driver_block_limit_bytes=" << max_bytes
                << " driver_texel_limit=" << max_texels
                << " driver_limits_queried=" << driver_limits_queried
                << " gl_error=" << gl_error
                << " memory_domain=" << (memory ? surface_paint_host_memory_rejection_name(memory->kind) : "none")
                << " memory_snapshot_valid=" << (memory && memory->snapshot_valid)
                << " memory_used_bytes=" << (memory ? memory->used_bytes : 0u)
                << " memory_limit_bytes=" << (memory ? memory->limit_bytes : 0u)
                << " memory_requested_bytes=" << (memory ? memory->requested_bytes : 0u);
        }); } catch (...) {}
        return false;
    };
    if (abandoned) return reject("context_abandoned");
    if (!value || !program || !header_buffer) return reject("invalid_argument");
    if (buffer) return reject("already_created");
    const std::thread::id current_thread = std::this_thread::get_id();
    if (owner_thread_bound && owner_thread != current_thread) return reject("owner_thread");
    owner_thread = current_thread;
    owner_thread_bound = true;
    display_segment = false;
    archive = std::move(value);
    cold_page_backing = archive_has_cold_page_backing(*archive);
    root_capacity = archive_root_capacity(*archive);
    block_directory_capacity =
        archive_block_directory_capacity(*archive);
    cached_block_capacity =
        archive_cached_block_capacity(*archive, block_capacity);
    requested_bytes = estimate_resident_bytes(*archive, block_capacity);
    if (root_capacity == 0u || block_directory_capacity == 0u)
        return reject("directory_capacity");
    // One root is the smallest admission unit. A fully resident display
    // archive has no eviction pressure, so it can admit a root up to the
    // archive size; the bounded working window keeps the historical half-
    // capacity reserve so pinned COW dependencies and the next draw coexist.
    draw_reserve_blocks = archive_draw_reserve(*archive, cached_block_capacity);
    if (archive->blocks.size() > cached_block_capacity &&
        draw_reserve_blocks > cached_block_capacity / 2u)
        return reject("root_draw_reserve");
    if (draw_reserve_blocks > cached_block_capacity) return reject("root_cache_capacity");
    const uint64_t page_offset = archive->source_root_count + uint64_t(root_capacity) * 5u;
    const uint64_t words = page_offset + block_directory_capacity +
        uint64_t(cached_block_capacity) * kGpuPaintArchiveBlockWords;
    driver_limits_queried = true;
    ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_bytes);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
    if (words > uint64_t(std::max(0, max_texels)) || words * 4u > uint64_t(std::max<GLint64>(0, max_bytes)))
        return reject("driver_buffer_limit");
    constexpr size_t upload_chunk_roots = 65'536u;
    SurfacePaintHostVector<uint32_t> facets;
    SurfacePaintHostVector<GpuPaintArchiveNode> roots;
    try {
        pinned.emplace();
        slots.assign(cached_block_capacity, invalid);
        block_slots.assign(archive->blocks.size(), invalid);
        facets.reserve(std::min<size_t>(upload_chunk_roots, archive->roots.size()));
        roots.reserve(std::min<size_t>(upload_chunk_roots, archive->roots.size()));
    } catch (const SurfacePaintHostMemoryScopeExceeded& error) {
        reject("host_memory", GL_NO_ERROR, &error.rejection);
        release();
        return false;
    } catch (const SurfacePaintHostMemoryExceeded& error) {
        reject("host_memory", GL_NO_ERROR, &error.rejection);
        release();
        return false;
    } catch (const std::bad_alloc&) {
        reject("host_allocation");
        release();
        return false;
    }
    ::glGenBuffers(1, &buffer);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(words * 4u), nullptr, GL_DYNAMIC_DRAW);
    gpu_paint_track_buffer_allocation("page_cache.create", buffer, words * 4u);
    const uint32_t empty = invalid;
#ifndef __APPLE__
    ::Slic3r::GUI::paint_compute::ClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, 0,
        static_cast<GLsizeiptr>(archive->source_root_count) * 4u, GL_RED_INTEGER, GL_UNSIGNED_INT, &empty);
    ::Slic3r::GUI::paint_compute::ClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI,
        static_cast<GLintptr>(archive->source_root_count) * 4u,
        static_cast<GLsizeiptr>(root_capacity) * 4u,
        GL_RED_INTEGER, GL_UNSIGNED_INT, &empty);
#endif
    // A dense height stroke may replace every source root. Upload the compact
    // root table in bounded chunks instead of retaining another model-sized
    // facet + node copy (about 160 MiB for 8.4M roots) on the GUI thread.
    for (size_t first = 0; first < archive->roots.size(); first += upload_chunk_roots) {
        const size_t count = std::min(upload_chunk_roots, archive->roots.size() - first);
        facets.resize(count);
        roots.resize(count);
        for (size_t i = 0; i < count; ++i) {
            facets[i] = archive->roots[first + i].facet;
            roots[i] = archive->roots[first + i].node;
        }
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER,
            static_cast<GLintptr>(archive->source_root_count + first) * 4u,
            static_cast<GLsizeiptr>(count) * 4u, facets.data());
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER,
            static_cast<GLintptr>(archive->source_root_count + root_capacity + first * 4u) * 4u,
            static_cast<GLsizeiptr>(count) * sizeof(GpuPaintArchiveNode), roots.data());
    }
#ifdef __APPLE__
    // Populate a new shared buffer before the first GPU encoder retains it.
    // Otherwise the queued clears force every chunk into simultaneous staging.
    // The uploaded facet IDs already occupy the prefix of the second array.
    ::Slic3r::GUI::paint_compute::ClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, 0,
        static_cast<GLsizeiptr>(archive->source_root_count) * 4u, GL_RED_INTEGER, GL_UNSIGNED_INT, &empty);
    if (archive->roots.size() < root_capacity)
        ::Slic3r::GUI::paint_compute::ClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI,
            static_cast<GLintptr>(archive->source_root_count + archive->roots.size()) * 4u,
            static_cast<GLsizeiptr>(root_capacity - archive->roots.size()) * 4u,
            GL_RED_INTEGER, GL_UNSIGNED_INT, &empty);
#endif
    ::Slic3r::GUI::paint_compute::ClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI,
        static_cast<GLintptr>(page_offset * 4u),
        static_cast<GLsizeiptr>(uint64_t(block_directory_capacity) * 4u),
        GL_RED_INTEGER, GL_UNSIGNED_INT, &empty);
    ::glGenTextures(1, &texture);
    ::glBindTexture(GL_TEXTURE_BUFFER, texture);
    ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, buffer);
    // The root list is compact; build its dense GPU lookup without an N-sized
    // CPU directory or N tiny driver calls. Page payloads stay on the host.
    ::Slic3r::GUI::paint_compute::UseProgram(program);
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_working_abi_version"), kGpuPaintPersistentHierarchyWorkingAbiVersion);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0u, header_buffer);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1u, buffer);
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_mode"), 12u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_root_override_capacity"), root_capacity);
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_indexed_mode_end"), static_cast<uint32_t>(archive->roots.size()));
    GLint max_groups = 0;
    ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0, &max_groups);
    if (max_groups <= 0) { reject("driver_work_group_limit"); release(); return false; }
    const uint64_t chunk = uint64_t(max_groups) * 64u;
    for (uint64_t first = 0; first < archive->roots.size(); first += chunk) {
        ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_indexed_mode_base"), static_cast<GLuint>(first));
        ::Slic3r::GUI::paint_compute::DispatchCompute(static_cast<GLuint>((std::min<uint64_t>(chunk, archive->roots.size() - first) + 63u) / 64u), 1u, 1u);
    }
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    const auto error = ::Slic3r::GUI::paint_compute::GetError();
    if (error != GL_NO_ERROR) { reject("gl_create_or_upload", error); release(); return false; }
    resident_bytes = words * 4u;
    return true;
}

bool GpuPaintWorkingPageCache::create_incremental(
    std::shared_ptr<const GpuPaintWorkingPageArchive> value,
    const GpuPaintWorkingPageCache& previous, GLuint program,
    GLuint header_buffer, uint32_t block_capacity)
{
    if (abandoned || !value || !previous.archive || !program || !header_buffer || buffer ||
        !previous.buffer || previous.failed ||
        previous.archive->source_root_count != value->source_root_count ||
        previous.archive->revision ==
            std::numeric_limits<uint64_t>::max() ||
        (value->revision <= previous.archive->revision ||
         value->checkpoint_base.lock() != previous.archive) ||
        value->roots.size() < previous.archive->roots.size())
        return false;
    const std::thread::id current_thread = std::this_thread::get_id();
    if ((owner_thread_bound && owner_thread != current_thread) ||
        (previous.owner_thread_bound && previous.owner_thread != current_thread))
        return false;
    owner_thread = current_thread;
    owner_thread_bound = true;
    display_segment = false;
    archive = std::move(value);
    cold_page_backing = archive_has_cold_page_backing(*archive);
    const size_t inherited_roots = previous.archive->roots.size();
    root_capacity = std::max(previous.root_capacity,
        archive_root_capacity(*archive));
    block_directory_capacity =
        archive_block_directory_capacity(*archive);
    const uint32_t available_blocks = static_cast<uint32_t>(
        std::min<size_t>(archive->blocks.size(),
                         std::numeric_limits<uint32_t>::max()));
    cached_block_capacity = std::min(available_blocks,
        std::max(previous.cached_block_capacity,
                 archive_cached_block_capacity(*archive, block_capacity)));
    if (root_capacity == 0u || block_directory_capacity == 0u ||
        archive->roots.size() > root_capacity ||
        archive->blocks.size() > block_directory_capacity)
        return false;
    const auto& changed = archive->checkpoint_changed_root_indices;
    if (!std::is_sorted(changed.begin(), changed.end()) ||
        std::adjacent_find(changed.begin(), changed.end()) != changed.end() ||
        std::any_of(changed.begin(), changed.end(), [&](uint32_t index) {
            return index >= archive->roots.size() ||
                   archive->roots[index].facet >= archive->source_root_count;
        }))
        return false;
    const auto appended = std::lower_bound(
        changed.begin(), changed.end(), static_cast<uint32_t>(inherited_roots));
    if (static_cast<size_t>(changed.end() - appended) !=
        archive->roots.size() - inherited_roots)
        return false;
    for (size_t offset = 0u; appended + offset != changed.end(); ++offset) {
        if (*(appended + offset) != inherited_roots + offset)
            return false;
    }

    draw_reserve_blocks = archive_draw_reserve(
        *archive, cached_block_capacity);
    if ((archive->blocks.size() > cached_block_capacity &&
         draw_reserve_blocks > cached_block_capacity / 2u) ||
        draw_reserve_blocks > cached_block_capacity)
        return false;

    const uint64_t page_offset = archive->source_root_count +
        uint64_t(root_capacity) * 5u;
    const uint64_t words = page_offset + block_directory_capacity +
        uint64_t(cached_block_capacity) * kGpuPaintArchiveBlockWords;
    GLint64 max_bytes = 0;
    GLint max_texels = 0;
    ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_bytes);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
    if (words > uint64_t(std::max(0, max_texels)) ||
        words * 4u > uint64_t(std::max<GLint64>(0, max_bytes)))
        return false;

    SurfacePaintHostVector<uint32_t> patch_words;
    try {
        pinned.emplace();
        slots.assign(cached_block_capacity, invalid);
        block_slots.assign(archive->blocks.size(), invalid);
        if (!changed.empty())
            patch_words.reserve(size_t(incremental_patch_root_capacity) * incremental_patch_record_words);
    } catch (const std::bad_alloc&) {
        release();
        return false;
    }
    GLint old_copy_read = 0;
    GLint old_copy_write = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_READ_BUFFER_BINDING, &old_copy_read);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &old_copy_write);
    ::glGenBuffers(1, &buffer);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferData(GL_COPY_WRITE_BUFFER,
        static_cast<GLsizeiptr>(words * 4u), nullptr, GL_DYNAMIC_DRAW);
    gpu_paint_track_buffer_allocation("page_cache.incremental", buffer, words * 4u);
    const uint32_t empty = invalid;
    const uint64_t old_page_offset = previous.archive->source_root_count +
        uint64_t(previous.root_capacity) * 5u;
    const uint64_t old_payload_offset = old_page_offset +
        previous.block_directory_capacity;
    const uint64_t payload_offset = page_offset + block_directory_capacity;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, previous.buffer);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, buffer);
    const auto copy_words = [&](uint64_t source_word, uint64_t destination_word,
                                uint64_t word_count) {
        if (word_count == 0u) return;
        ::Slic3r::GUI::paint_compute::CopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER,
            static_cast<GLintptr>(source_word * 4u),
            static_cast<GLintptr>(destination_word * 4u),
            static_cast<GLsizeiptr>(word_count * 4u));
    };
    copy_words(0u, 0u, archive->source_root_count);
    copy_words(previous.archive->source_root_count,
        archive->source_root_count, inherited_roots);
    copy_words(previous.archive->source_root_count + previous.root_capacity,
        archive->source_root_count + root_capacity,
        inherited_roots * 4u);
    const uint32_t inherited_slots = std::min(
        previous.cached_block_capacity, cached_block_capacity);
    copy_words(old_payload_offset, payload_offset,
        uint64_t(inherited_slots) * kGpuPaintArchiveBlockWords);
    ::Slic3r::GUI::paint_compute::ClearBufferSubData(GL_COPY_WRITE_BUFFER, GL_R32UI,
        static_cast<GLintptr>(page_offset * 4u),
        static_cast<GLsizeiptr>(uint64_t(block_directory_capacity) * 4u),
        GL_RED_INTEGER, GL_UNSIGNED_INT, &empty);

    for (uint32_t slot = 0u; slot < inherited_slots; ++slot) {
        const uint32_t block = previous.slots[slot];
        if (block == invalid || block >= archive->blocks.size() ||
            block >= previous.archive->blocks.size())
            continue;
        const bool materialized_same =
            archive->blocks[block] == previous.archive->blocks[block] &&
            archive->blocks[block] != nullptr;
        const bool canonical_same = archive->blocks[block] == nullptr &&
            previous.archive->blocks[block] == nullptr &&
            (block >= archive->cold_blocks.size() || !archive->cold_blocks[block]) &&
            (block >= previous.archive->cold_blocks.size() || !previous.archive->cold_blocks[block]) &&
            archive->canonical_source == previous.archive->canonical_source &&
            block < archive->canonical_live_blocks.size() &&
            block < previous.archive->canonical_live_blocks.size() &&
            archive->canonical_live_blocks[block] != 0u &&
            previous.archive->canonical_live_blocks[block] != 0u;
        const bool cold_same = block < archive->cold_blocks.size() &&
            block < previous.archive->cold_blocks.size() &&
            archive->cold_blocks[block] &&
            archive->cold_blocks[block] == previous.archive->cold_blocks[block] &&
            !archive->blocks[block] && !previous.archive->blocks[block];
        if (!materialized_same && !canonical_same && !cold_same)
            continue;
        slots[slot] = block;
        block_slots[block] = slot;
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_COPY_WRITE_BUFFER,
            static_cast<GLintptr>((page_offset + block) * 4u),
            sizeof(slot), &slot);
    }
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, static_cast<GLuint>(old_copy_read));
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, static_cast<GLuint>(old_copy_write));
    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
        release();
        return false;
    }

    if (!archive->checkpoint_changed_root_indices.empty()) {
        constexpr size_t patch_roots = incremental_patch_root_capacity;
        // The patch words were admitted by the shared host allocator before GL creation.
        GLuint patch_buffer = 0u;
        ::glGenBuffers(1, &patch_buffer);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, patch_buffer);
        ::Slic3r::GUI::paint_compute::BufferData(GL_SHADER_STORAGE_BUFFER,
            static_cast<GLsizeiptr>(incremental_patch_buffer_bytes),
            nullptr, GL_STREAM_DRAW);
        gpu_paint_track_buffer_allocation("page_cache.incremental_patch", patch_buffer,
            incremental_patch_buffer_bytes);
        const auto delete_patch_buffer = [&] {
            gpu_paint_track_buffer_retirement(patch_buffer);
            if (patch_buffer) ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &patch_buffer);
            patch_buffer = 0u;
        };
        ::Slic3r::GUI::paint_compute::UseProgram(program);
        const GLint abi_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(
            program, "u_working_abi_version");
        const GLint mode_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_mode");
        const GLint capacity_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(
            program, "u_root_override_capacity");
        const GLint base_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(
            program, "u_indexed_mode_base");
        const GLint end_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(
            program, "u_indexed_mode_end");
        if (!patch_buffer || abi_location < 0 || mode_location < 0 ||
            capacity_location < 0 || base_location < 0 || end_location < 0) {
            delete_patch_buffer();
            release();
            return false;
        }
        ::Slic3r::GUI::paint_compute::Uniform1ui(abi_location,
            kGpuPaintPersistentHierarchyWorkingAbiVersion);
        ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 13u);
        ::Slic3r::GUI::paint_compute::Uniform1ui(capacity_location, root_capacity);
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0u, header_buffer);
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1u, buffer);
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 13u, patch_buffer);
        for (size_t first = 0u;
             first < archive->checkpoint_changed_root_indices.size();
             first += patch_roots) {
            const size_t count = std::min(
                patch_roots,
                archive->checkpoint_changed_root_indices.size() - first);
            patch_words.clear();
            for (size_t offset = 0u; offset < count; ++offset) {
                const uint32_t root_index =
                    archive->checkpoint_changed_root_indices[first + offset];
                if (root_index >= archive->roots.size()) {
                    delete_patch_buffer();
                    release();
                    return false;
                }
                const auto& root = archive->roots[root_index];
                patch_words.push_back(root.facet);
                patch_words.push_back(root_index);
                patch_words.insert(patch_words.end(),
                    root.node.begin(), root.node.end());
            }
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, patch_buffer);
            ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                static_cast<GLsizeiptr>(patch_words.size() * sizeof(uint32_t)),
                patch_words.data());
            gpu_paint_track_buffer_transfer(patch_buffer,
                patch_words.size() * sizeof(uint32_t), 0u);
            ::Slic3r::GUI::paint_compute::Uniform1ui(base_location, 0u);
            ::Slic3r::GUI::paint_compute::Uniform1ui(end_location, static_cast<GLuint>(count));
            ::Slic3r::GUI::paint_compute::DispatchCompute(static_cast<GLuint>((count + 63u) / 64u),
                1u, 1u);
            ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                              GL_BUFFER_UPDATE_BARRIER_BIT);
        }
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 13u, 0u);
        delete_patch_buffer();
    }

    ::glGenTextures(1, &texture);
    ::glBindTexture(GL_TEXTURE_BUFFER, texture);
    ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, buffer);
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_TEXTURE_FETCH_BARRIER_BIT |
                      GL_BUFFER_UPDATE_BARRIER_BIT);
    if (!texture || ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
        release();
        return false;
    }
    uploaded_bytes = previous.uploaded_bytes;
    eviction_count = previous.eviction_count;
    resident_bytes = words * 4u;
    return true;
}

size_t GpuPaintWorkingPageCache::required_pin_blocks(const std::vector<uint32_t>& facets, bool include_retained) const
{
    auto needed = include_retained && pinned ? *pinned : BlockSet{};
    for (uint32_t facet : facets) if (const auto* r = archive->root(facet)) {
        if (r->blocks) needed.insert(r->blocks->begin(), r->blocks->end());
    }
    return needed.size();
}

bool GpuPaintWorkingPageCache::pin_roots(const std::vector<uint32_t>& facets)
{
    if (!pinned) return false;
    auto needed = *pinned;
    for (uint32_t facet : facets) if (const auto* r = archive->root(facet)) {
        if (r->blocks) needed.insert(r->blocks->begin(), r->blocks->end());
    }
    last_pin_required_blocks = needed.size();
    // Every unrelated draw root fits beside this pinned set. The reserve
    // follows actual transitive block dependencies; total GPU storage is fixed.
    if (needed.size() > pin_limit_blocks()) return false;
    const auto previous_rejections = surface_paint_host_memory_thread_rejections();
    if (!ensure(needed)) {
        if (!failed && surface_paint_host_memory_thread_rejections() != previous_rejections)
            throw SurfacePaintHostMemoryExceeded();
        return false;
    }
    if (needed != *pinned) invalidate_draw_plan();
    pinned->swap(needed);
    return true;
}

bool GpuPaintWorkingPageCache::prepare_active()
try
{
    // COW child links depend on pins in the primary working cache. A previous
    // archive draw may have selected a display-only segment whose directory
    // intentionally omits those pages. Switch only after residency succeeds;
    // callers must then bind active_display_texture() before submitting COW.
    ++timing.active_restore_calls;
    const uint64_t loaded_before = timing.loaded_blocks;
    if (!pinned) return false;
    const bool resident = ensure(*pinned);
    timing.active_restore_blocks += timing.loaded_blocks - loaded_before;
    if (!resident) return false;
    active_display_segment = 0u;
    return true;
}
catch (const std::bad_alloc&) { return false; }

void GpuPaintWorkingPageCache::collect_display_memory(
    GpuPaintMemoryInventory& inventory) const noexcept
{
    inventory.buffer("paged.cache", buffer);
    for (const auto& segment : display_segments)
        if (segment != nullptr)
            inventory.buffer("paged.cache.segment", segment->buffer);
}

bool GpuPaintWorkingPageCache::display_reuse_complete() const noexcept
{
    if (deferred_seed_source == nullptr)
        return true;
    return std::all_of(display_ranges.begin(), display_ranges.end(),
        [](const DisplayRange& range) { return range.seeded; });
}

bool GpuPaintWorkingPageCache::retire_display_seed_source() noexcept
{
    if (owner_thread_bound && owner_thread != std::this_thread::get_id())
        return false;
    deferred_seed_source = nullptr;
    return true;
}

bool GpuPaintWorkingPageCache::can_rebind_cold_archive(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& value) const noexcept
{
    if (failed || !archive || !value ||
        (owner_thread_bound && owner_thread != std::this_thread::get_id()) ||
        value->cold_origin.lock() != archive ||
        value->revision != archive->revision ||
        value->source_page_capacity != archive->source_page_capacity ||
        value->source_root_count != archive->source_root_count ||
        value->roots.size() != archive->roots.size() ||
        value->blocks.size() != archive->blocks.size() ||
        value->cold_blocks.size() != value->blocks.size() ||
        value->canonical_source != archive->canonical_source ||
        value->page_semantic_tree != archive->page_semantic_tree)
        return false;
    for (const auto& segment : display_segments)
        if (segment && (segment->archive != archive ||
                        !segment->can_rebind_cold_archive(value)))
            return false;
    return true;
}

void GpuPaintWorkingPageCache::publish_cold_archive(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& value) noexcept
{
    if (plan_archive == archive.get()) plan_archive = value.get();
    archive = value;
    cold_page_backing = true;
    deferred_seed_source = nullptr;
    for (const auto& segment : display_segments)
        if (segment) segment->publish_cold_archive(value);
}

bool GpuPaintWorkingPageCache::rebind_cold_archive(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& value) noexcept
{
    if (!can_rebind_cold_archive(value)) return false;
    publish_cold_archive(value);
    return true;
}

GLuint GpuPaintWorkingPageCache::active_display_texture() const noexcept
{
    if (active_display_segment == 0u ||
        active_display_segment > display_segments.size())
        return texture;
    const auto& segment = display_segments[active_display_segment - 1u];
    return segment && !segment->failed ? segment->texture : texture;
}

bool GpuPaintWorkingPageCache::create_display_segment_from(
    const GpuPaintWorkingPageCache& source, uint32_t block_capacity)
{
    if (buffer || source.failed || source.display_segment || !source.archive ||
        !source.buffer || !source.texture || block_capacity == 0u ||
        source.owner_thread != std::this_thread::get_id())
        return false;

    const std::thread::id current_thread = std::this_thread::get_id();
    if (owner_thread_bound && owner_thread != current_thread) return false;
    owner_thread = current_thread;
    owner_thread_bound = true;
    display_segment = true;
    archive = source.archive;
    cold_page_backing = source.cold_page_backing;

    // Render uniforms describe one layout for every TBO used by an archive
    // draw. An incrementally reused primary cache may retain a larger root
    // capacity than a fresh archive-size calculation, so preserve its exact
    // metadata layout in every display segment.
    root_capacity = source.root_capacity;
    block_directory_capacity = source.block_directory_capacity;
    cached_block_capacity = archive_cached_block_capacity(*archive, block_capacity);
    draw_reserve_blocks = 0u;
    if (root_capacity == 0u || block_directory_capacity == 0u ||
        cached_block_capacity == 0u ||
        cached_block_capacity != block_capacity ||
        archive->roots.size() > root_capacity ||
        archive->blocks.size() > block_directory_capacity)
        return false;

    const uint64_t page_offset = archive->source_root_count +
        uint64_t(root_capacity) * 5u;
    const uint64_t words = page_offset + block_directory_capacity +
        uint64_t(cached_block_capacity) * kGpuPaintArchiveBlockWords;
    GLint64 max_bytes = 0;
    GLint max_texels = 0;
    ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_bytes);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
    if (words > uint64_t(std::max(0, max_texels)) ||
        words * 4u > uint64_t(std::max<GLint64>(0, max_bytes)))
        return false;

    try {
        pinned.emplace();
        slots.assign(cached_block_capacity, invalid);
        block_slots.assign(archive->blocks.size(), invalid);
    } catch (const std::bad_alloc&) {
        release();
        return false;
    }
    GLint old_copy_read = 0, old_copy_write = 0, old_texture = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_READ_BUFFER_BINDING, &old_copy_read);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &old_copy_write);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &old_texture);
    ::glGenBuffers(1, &buffer);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferData(GL_COPY_WRITE_BUFFER,
        static_cast<GLsizeiptr>(words * 4u), nullptr, GL_DYNAMIC_DRAW);
    gpu_paint_track_buffer_allocation(
        "page_cache.display_segment", buffer, words * 4u);

    // The dense root directory, compact root list and root nodes are immutable
    // archive metadata. Copy them from the primary cache in one GPU operation;
    // the block directory and payload remain private to this segment.
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, source.buffer);
    ::Slic3r::GUI::paint_compute::CopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0,
        static_cast<GLsizeiptr>(page_offset * 4u));
    const uint32_t empty = invalid;
    ::Slic3r::GUI::paint_compute::ClearBufferSubData(GL_COPY_WRITE_BUFFER, GL_R32UI,
        static_cast<GLintptr>(page_offset * 4u),
        static_cast<GLsizeiptr>(uint64_t(block_directory_capacity) * 4u),
        GL_RED_INTEGER, GL_UNSIGNED_INT, &empty);
    ::glGenTextures(1, &texture);
    ::glBindTexture(GL_TEXTURE_BUFFER, texture);
    ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, buffer);
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT |
                      GL_TEXTURE_FETCH_BARRIER_BIT);
    const bool okay = buffer != 0u && texture != 0u &&
        ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, static_cast<GLuint>(old_copy_read));
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, static_cast<GLuint>(old_copy_write));
    ::glBindTexture(GL_TEXTURE_BUFFER, static_cast<GLuint>(old_texture));
    if (!okay) {
        release();
        return false;
    }
    resident_bytes = words * 4u;
    return true;
}

bool GpuPaintWorkingPageCache::find_resident_payload(
    uint32_t block, const GpuPaintWorkingPageCache*& owner,
    uint32_t& slot) const noexcept
{
    if (block < block_slots.size() && block_slots[block] != invalid) {
        owner = this;
        slot = block_slots[block];
        return true;
    }
    for (const auto& segment : display_segments) {
        if (segment != nullptr && segment->find_resident_payload(block, owner, slot))
            return true;
    }
    return false;
}

bool GpuPaintWorkingPageCache::seed_resident_payloads_from(
    const GpuPaintWorkingPageCache& previous,
    const BlockList& needed)
{
    if (!archive || !previous.archive || !buffer || !previous.buffer ||
        needed.empty() || owner_thread != std::this_thread::get_id() ||
        (previous.owner_thread_bound &&
         previous.owner_thread != std::this_thread::get_id()))
        return true;

    struct Copy {
        const GpuPaintWorkingPageCache* owner = nullptr;
        uint32_t source_slot = invalid;
        uint32_t destination_slot = invalid;
        uint32_t block = invalid;
    };
    SurfacePaintHostVector<Copy> copies;
    try {
        copies.reserve(std::min<size_t>(needed.size(), slots.size()));
    } catch (const std::bad_alloc&) {
        return false;
    }

    uint32_t destination = 0u;
    for (uint32_t block : needed) {
        if (block >= archive->blocks.size() ||
            block >= previous.archive->blocks.size() ||
            block_slots[block] != invalid)
            continue;
        const GpuPaintWorkingPageCache* owner = nullptr;
        uint32_t source_slot = invalid;
        if (!previous.find_resident_payload(block, owner, source_slot) ||
            owner == nullptr || source_slot == invalid)
            continue;
        const bool materialized_same =
            archive->blocks[block] != nullptr &&
            archive->blocks[block] == owner->archive->blocks[block];
        const bool canonical_same =
            archive->blocks[block] == nullptr &&
            owner->archive->blocks[block] == nullptr &&
            (block >= archive->cold_blocks.size() || !archive->cold_blocks[block]) &&
            (block >= owner->archive->cold_blocks.size() || !owner->archive->cold_blocks[block]) &&
            archive->canonical_source == owner->archive->canonical_source &&
            block < archive->canonical_live_blocks.size() &&
            block < owner->archive->canonical_live_blocks.size() &&
            archive->canonical_live_blocks[block] != 0u &&
            owner->archive->canonical_live_blocks[block] != 0u;
        const bool cold_same = block < archive->cold_blocks.size() &&
            block < owner->archive->cold_blocks.size() &&
            archive->cold_blocks[block] &&
            archive->cold_blocks[block] == owner->archive->cold_blocks[block] &&
            !archive->blocks[block] && !owner->archive->blocks[block];
        if (!materialized_same && !canonical_same && !cold_same)
            continue;
        while (destination < slots.size() && slots[destination] != invalid)
            ++destination;
        if (destination == slots.size())
            break;
        slots[destination] = block;
        block_slots[block] = destination;
        copies.push_back({owner, source_slot, destination, block});
        ++destination;
    }
    if (copies.empty())
        return true;

    GLint old_read = 0, old_write = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_READ_BUFFER_BINDING, &old_read);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &old_write);
    const uint64_t page_offset = archive->source_root_count +
        uint64_t(root_capacity) * 5u;
    const auto fail = [&]() {
        for (const Copy& copy : copies) {
            if (copy.block < block_slots.size() &&
                block_slots[copy.block] == copy.destination_slot)
                block_slots[copy.block] = invalid;
            if (copy.destination_slot < slots.size() &&
                slots[copy.destination_slot] == copy.block)
                slots[copy.destination_slot] = invalid;
        }
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, static_cast<GLuint>(old_read));
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, static_cast<GLuint>(old_write));
        return false;
    };

    // Needed blocks are sorted, but their old slots may come from the primary
    // cache or different display segments. Coalesce only when both the owner
    // and the physical slots are contiguous; this reduces thousands of small
    // copy commands without changing page identity or directory publication.
    for (size_t first_copy = 0u; first_copy < copies.size();) {
        size_t end_copy = first_copy + 1u;
        while (end_copy < copies.size()) {
            const Copy& previous_copy = copies[end_copy - 1u];
            const Copy& next_copy = copies[end_copy];
            if (next_copy.owner != previous_copy.owner ||
                next_copy.source_slot != previous_copy.source_slot + 1u ||
                next_copy.destination_slot != previous_copy.destination_slot + 1u)
                break;
            ++end_copy;
        }
        const Copy& first = copies[first_copy];
        const uint64_t source_page_offset = first.owner->archive->source_root_count +
            uint64_t(first.owner->root_capacity) * 5u +
            first.owner->block_directory_capacity +
            uint64_t(first.source_slot) * kGpuPaintArchiveBlockWords;
        const uint64_t destination_page_offset = page_offset +
            block_directory_capacity +
            uint64_t(first.destination_slot) * kGpuPaintArchiveBlockWords;
        const uint64_t copy_words = uint64_t(end_copy - first_copy) *
            kGpuPaintArchiveBlockWords;
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, first.owner->buffer);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, buffer);
        ::Slic3r::GUI::paint_compute::CopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER,
            static_cast<GLintptr>(source_page_offset * 4u),
            static_cast<GLintptr>(destination_page_offset * 4u),
            static_cast<GLsizeiptr>(copy_words * 4u));
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR)
            return fail();
        first_copy = end_copy;
    }

    uint32_t first = std::numeric_limits<uint32_t>::max();
    uint32_t last = 0u;
    for (const Copy& copy : copies) {
        first = std::min(first, copy.block);
        last = std::max(last, copy.block);
    }
    if (first <= last) {
        SurfacePaintHostVector<uint32_t> directory;
        try {
            directory.assign(block_slots.begin() + first,
                block_slots.begin() + last + 1u);
        } catch (const std::bad_alloc&) {
            return fail();
        }
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, buffer);
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_COPY_WRITE_BUFFER,
            static_cast<GLintptr>((page_offset + first) * 4u),
            static_cast<GLsizeiptr>(directory.size() * sizeof(uint32_t)),
            directory.data());
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT |
                          GL_TEXTURE_FETCH_BARRIER_BIT);
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR)
            return fail();
    }
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, static_cast<GLuint>(old_read));
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, static_cast<GLuint>(old_write));
    return true;
}

bool GpuPaintWorkingPageCache::build_display_segments(
    uint32_t segment_capacity, uint64_t allocation_budget,
    const GpuPaintWorkingPageCache* previous)
{
    if (!archive || failed || display_segment || !buffer || !texture ||
        !display_segments.empty() || (pinned && !pinned->empty()) ||
        owner_thread != std::this_thread::get_id() ||
        segment_capacity == 0u || segment_capacity < cached_block_capacity ||
        archive->blocks.size() <= cached_block_capacity)
        return false;

    decltype(display_ranges) ranges;
    try {
        // Keep the primary cache bounded for the working/COW path, while
        // allowing display-only segments to pack more payload blocks. Using
        // 192-block segments duplicates the archive metadata dozens of times
        // and can exhaust the display budget before all pages are resident.
        const uint32_t primary_capacity = cached_block_capacity;
        DisplayRange current;
        current.first = 0u;
        uint32_t current_capacity = primary_capacity;
        BlockSet needed;
        for (uint32_t root_index = 0u;
             root_index < archive->roots.size(); ++root_index) {
            const auto& root = archive->roots[root_index];
            size_t extra = 0u;
            if (root.blocks) {
                for (uint32_t block : *root.blocks) {
                    if (block >= archive->blocks.size())
                        return false;
                    if (!needed.count(block))
                        ++extra;
                }
            }
            if (extra > current_capacity) {
                // A single root can depend on more blocks than the bounded
                // working cache. Keep an empty primary range and let a
                // display segment own the first root; this is display-only
                // state and does not weaken working-cache admission.
                if (ranges.empty() && current.first == root_index &&
                    root_index == 0u && current_capacity < segment_capacity) {
                    current.end = 0u;
                    ranges.push_back(std::move(current));
                    current = DisplayRange{};
                    current.first = 0u;
                    current_capacity = segment_capacity;
                    needed.clear();
                    extra = root.blocks ? root.blocks->size() : 0u;
                }
            }
            if (extra > current_capacity)
                return false;
            if (!needed.empty() && needed.size() + extra > current_capacity) {
                current.end = root_index;
                current.blocks.assign(needed.begin(), needed.end());
                std::sort(current.blocks.begin(), current.blocks.end());
                ranges.push_back(std::move(current));
                current = DisplayRange{};
                current.first = root_index;
                current_capacity = segment_capacity;
                needed.clear();
            }
            if (root.blocks)
                needed.insert(root.blocks->begin(), root.blocks->end());
        }
        if (current.first < archive->roots.size()) {
            current.end = static_cast<uint32_t>(archive->roots.size());
            current.blocks.assign(needed.begin(), needed.end());
            std::sort(current.blocks.begin(), current.blocks.end());
            ranges.push_back(std::move(current));
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    if (ranges.size() <= 1u)
        return false;

    const uint64_t metadata_words = archive->source_root_count +
        uint64_t(root_capacity) * 5u + block_directory_capacity;
    uint64_t extra_bytes = 0u;
    for (size_t index = 1u; index < ranges.size(); ++index) {
        const uint64_t blocks = ranges[index].blocks.size();
        const uint64_t bytes = blocks <=
                (std::numeric_limits<uint64_t>::max() / 4u - metadata_words) /
                    kGpuPaintArchiveBlockWords ?
            (metadata_words + blocks * kGpuPaintArchiveBlockWords) * 4u : 0u;
        if (bytes == 0u ||
            extra_bytes > std::numeric_limits<uint64_t>::max() - bytes)
            return false;
        extra_bytes += bytes;
    }
    if (extra_bytes > allocation_budget)
        return false;

    decltype(display_segments) segments;
    try {
        segments.reserve(ranges.size() - 1u);
        for (size_t index = 1u; index < ranges.size(); ++index) {
            const uint32_t capacity = std::max<uint32_t>(
                1u, static_cast<uint32_t>(ranges[index].blocks.size()));
            auto segment = std::make_unique<GpuPaintWorkingPageCache>();
            if (!segment->create_display_segment_from(*this, capacity)) {
                return false;
            }
            segments.push_back(std::move(segment));
        }
    } catch (const std::bad_alloc&) {
        return false;
    }

    // The existing primary cache becomes segment zero. Keep its working
    // capacity and GL names intact; only add the extra display allocations.
    // Defer predecessor payload copies until a display range is actually
    // submitted. This keeps camera-frame preparation bounded and preserves
    // page reuse without rebuilding the complete archive synchronously.
    for (DisplayRange& range : ranges)
        range.seeded = previous == nullptr || range.first >= range.end;
    const uint64_t old_bytes = resident_bytes;
    if (old_bytes > std::numeric_limits<uint64_t>::max() - extra_bytes)
        return false;
    display_ranges = std::move(ranges);
    display_segments = std::move(segments);
    active_display_segment = 0u;
    deferred_seed_source = previous;
    resident_bytes = old_bytes + extra_bytes;
    invalidate_draw_plan();
    return true;
}

void GpuPaintWorkingPageCache::invalidate_draw_plan()
{
    decltype(draw_plan)().swap(draw_plan);
    plan_archive = nullptr;
    plan_revision = plan_bytes = 0;
    plan_capacity = 0;
}

uint64_t GpuPaintWorkingPageCache::release_optional_host_memory() noexcept
{
    if (owner_thread_bound && owner_thread != std::this_thread::get_id()) return 0u;
    uint64_t bytes = upload_staging_bytes() + plan_bytes;
    decltype(upload_staging){}.swap(upload_staging);
    invalidate_draw_plan();
    for (auto& segment : display_segments)
        if (segment != nullptr)
            bytes += segment->release_optional_host_memory();
    return bytes;
}

void GpuPaintWorkingPageCache::clear_pins()
{
    if (pinned && !pinned->empty()) invalidate_draw_plan();
    if (pinned) pinned->clear();
}

const GpuPaintWorkingPageCache::DrawBatch*
GpuPaintWorkingPageCache::find_draw_batch(uint32_t first, uint32_t limit,
    GpuPaintPageDrawAccess access) const
{
    for (const auto& batch : draw_plan)
        if (batch.first == first && batch.limit == limit &&
            batch.access == access) return &batch;
    return nullptr;
}

uint32_t GpuPaintWorkingPageCache::plan_draw(uint32_t first, uint32_t end_root,
    GpuPaintPageDrawAccess access)
try
{
    CacheCpuTimer timer(timing.plan_cpu_us);
    if (!archive || failed || !pinned) return 0;
    const size_t limit = std::min<size_t>(archive->roots.size(), end_root);
    if (first >= limit) return 0;
    if (!display_segments.empty()) {
        for (const auto& range : display_ranges)
            if (first >= range.first && first < range.end)
                return std::min<uint32_t>(static_cast<uint32_t>(limit - first), range.end - first);
        return 0u;
    }

    if (plan_archive != archive.get() || plan_revision != archive->revision ||
        plan_capacity != cached_block_capacity) {
        invalidate_draw_plan();
        plan_archive = archive.get();
        plan_revision = archive->revision;
        plan_capacity = cached_block_capacity;
    }
    if (const auto* batch = find_draw_batch(first, static_cast<uint32_t>(limit), access)) {
        ++draw_plan_hits;
        return batch->count;
    }
    ++draw_plan_misses;
    BlockSet needed;
    const uint32_t count = gpu_paint_plan_page_draw_batch(
        first, static_cast<uint32_t>(limit), cached_block_capacity, *pinned, access,
        [&](uint32_t root) { return archive->roots[root].blocks.get(); }, needed);
    if (count == 0u) return 0u;
    const uint32_t end = first + count;
    static const bool enabled = [] {
        const char* value = std::getenv("CREALITY_GPU_PAINT_DRAW_PLAN_CACHE");
        return !value || std::strcmp(value, "0") != 0;
    }();
    // Optional host scratch is bounded and charged to the archive allocator.
    // Allocation failure merely leaves the existing prepare path in service.
    const uint64_t bytes = needed.size() * sizeof(uint32_t);
    if (enabled && draw_plan.size() < 256u && bytes <= (8u << 20u) - plan_bytes) {
        try {
            DrawBatch batch;
            batch.first = first; batch.limit = static_cast<uint32_t>(limit);
            batch.count = end - first;
            batch.access = access;
            batch.blocks.assign(needed.begin(), needed.end());
            std::sort(batch.blocks.begin(), batch.blocks.end());
            draw_plan.push_back(std::move(batch));
            plan_bytes += bytes;
        } catch (const std::bad_alloc&) {}
    }
    return end - first;
}
catch (const std::bad_alloc&) { return 0u; }

uint32_t GpuPaintWorkingPageCache::plan_batch_count(uint32_t max_batches,
    GpuPaintPageDrawAccess access)
{
    // Parent-only preflight uses the same borrowed-residency policy as its
    // actual draw. Other consumers retain every compute pin. Neither planning
    // mode changes residency or pin ownership, and pin changes invalidate both.
    if (!archive || failed || !pinned) return 0;
    if (!display_segments.empty()) {
        if (display_ranges.size() > max_batches) return 0u;
        return static_cast<uint32_t>(display_ranges.size());
    }
    uint32_t first = 0, count = 0;
    while (first < archive->roots.size()) {
        if (count == max_batches) return 0;
        const uint32_t roots = plan_draw(first, UINT32_MAX, access);
        if (!roots) return 0;
        first += roots;
        ++count;
    }
    return count;
}

uint32_t GpuPaintWorkingPageCache::prepare_draw(uint32_t first, uint32_t end_root,
    GpuPaintPageDrawAccess access)
try
{
    if (!display_segments.empty()) {
        const uint32_t limit = static_cast<uint32_t>(std::min<size_t>(archive->roots.size(), end_root));
        for (size_t index = 0u; index < display_ranges.size(); ++index) {
            auto& range = display_ranges[index];
            if (first < range.first || first >= range.end) continue;
            const uint32_t requested_end = std::min(limit, range.end);
            if (requested_end <= first) return 0u;
            auto* segment = index == 0u ? this : display_segments[index - 1u].get();
            if (segment == nullptr || (index != 0u && segment == this))
                return 0u;
            const bool trace = gpu_paint_page_draw_trace_enabled();
            const bool seeded_before = range.seeded;
            const auto timing_before = trace ? segment->timing : GpuPaintPageCacheTiming{};
            const uint64_t range_started = trace ? PaintProfiling::timestamp_us() : 0u;
            // Do not recurse through prepare_draw() on a child cache. The
            // parent owns the root-to-segment dispatch. Seed unchanged pages
            // from the predecessor only when this range is first submitted;
            // changed pages are then loaded by ensure_sorted.
            if (!range.seeded) {
                if (deferred_seed_source != nullptr &&
                    !segment->seed_resident_payloads_from(
                        *deferred_seed_source, range.blocks))
                    return 0u;
                // A compact derivative can retire the optional predecessor.
                // ensure_sorted still fills every cold block from our exact
                // immutable archive before this range can be submitted.
                range.seeded = true;
            }
            const uint64_t ensure_started = trace ? PaintProfiling::timestamp_us() : 0u;
            const uint32_t count = segment->ensure_sorted(range.blocks) ?
                requested_end - first : 0u;
            const uint64_t range_finished = trace ? PaintProfiling::timestamp_us() : 0u;
            if (count != 0u) {
                active_display_segment = static_cast<uint32_t>(index);
                timing.parent_only_draw_batches +=
                    access == GpuPaintPageDrawAccess::ParentOnly ? 1u : 0u;
            }
            // The frame-level cache counters cover only segment zero.
            if (trace && (!seeded_before ||
                segment->timing.loaded_blocks != timing_before.loaded_blocks ||
                segment->timing.ensure_calls - timing_before.ensure_calls !=
                    segment->timing.resident_hits - timing_before.resident_hits)) {
                try {
                    PaintProfiling::log_info([&](auto& log) {
                        const auto& t = segment->timing;
                        log << "phase=gpu_paint_page_range_prepare"
                            << " archive_id=" << reinterpret_cast<uintptr_t>(archive.get())
                            << " archive_revision=" << archive->revision
                            << " parent_buffer=" << buffer << " buffer_id=" << segment->buffer
                            << " segment_index=" << index << " first_root=" << first
                            << " end_root=" << requested_end << " submitted_roots=" << count
                            << " needed_blocks=" << range.blocks.size()
                            << " seeded_before=" << seeded_before
                            << " predecessor_present=" << (deferred_seed_source != nullptr)
                            << " seed_wall_us=" << (seeded_before ? 0u : ensure_started - range_started)
                            << " ensure_wall_us=" << range_finished - ensure_started
                            << " range_wall_us=" << range_finished - range_started
                            << " ensure_cpu_us=" << t.ensure_us - timing_before.ensure_us
                            << " ensure_calls=" << t.ensure_calls - timing_before.ensure_calls
                            << " resident_hits=" << t.resident_hits - timing_before.resident_hits
                            << " loaded_blocks=" << t.loaded_blocks - timing_before.loaded_blocks
                            << " block_load_cpu_us=" << t.block_load_us - timing_before.block_load_us
                            << " upload_staging_us=" << t.upload_staging_us - timing_before.upload_staging_us
                            << " staged_bytes=" << t.staged_bytes - timing_before.staged_bytes
                            << " payload_upload_calls=" << t.payload_calls - timing_before.payload_calls
                            << " payload_upload_call_us=" << t.payload_call_us - timing_before.payload_call_us
                            << " directory_update_call_us=" << t.directory_call_us - timing_before.directory_call_us
                            << " gl_setup_finish_cpu_us=" << t.gl_setup_finish_us - timing_before.gl_setup_finish_us
                            << " timing_scope=cpu_wall_no_gpu_wait";
                    });
                } catch (...) {} // Diagnostics cannot reject an already prepared range.
            }
            return count;
        }
        return 0u;
    }
    const uint32_t count = plan_draw(first, end_root, access);
    if (!count) return 0;
    const uint32_t limit = static_cast<uint32_t>(std::min<size_t>(archive->roots.size(), end_root));
    const auto complete = [&](bool resident) {
        if (resident && access == GpuPaintPageDrawAccess::ParentOnly)
            ++timing.parent_only_draw_batches;
        return resident ? count : 0u;
    };
    if (const auto* batch = find_draw_batch(first, limit, access))
        return complete(ensure_sorted(batch->blocks));
    BlockSet needed;
    if (access != GpuPaintPageDrawAccess::ParentOnly && pinned) needed = *pinned;
    for (uint32_t index = first; index < first + count; ++index) {
        const auto& root = archive->roots[index];
        if (root.blocks) needed.insert(root.blocks->begin(), root.blocks->end());
    }
    return complete(ensure(needed));
}
catch (const std::bad_alloc&) { return 0u; }

bool GpuPaintWorkingPageCache::grow_display(uint32_t capacity, uint64_t allocation_budget)
{
    if (!archive || failed || !buffer || !texture || (pinned && !pinned->empty()) ||
        !display_segments.empty() ||
        owner_thread != std::this_thread::get_id() || capacity <= cached_block_capacity ||
        capacity > archive->blocks.size()) return false;
    // Metadata layout is unchanged: only append payload slots. No root scan,
    // CPU readback, physical page relocation or authority mutation is needed.
    const uint64_t bytes = resident_bytes +
        uint64_t(capacity - cached_block_capacity) * kGpuPaintArchiveBlockWords * 4u;
    if (bytes > allocation_budget || bytes > uint64_t(std::numeric_limits<GLsizeiptr>::max())) return false;
    GLint64 max_bytes = 0; GLint max_texels = 0;
    ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_bytes);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
    if (bytes > uint64_t(std::max<GLint64>(0, max_bytes)) ||
        bytes / 4u > uint64_t(std::max(0, max_texels))) return false;
    SlotList expanded;
    try { expanded = slots; expanded.resize(capacity, invalid); }
    catch (const std::bad_alloc&) { return false; }
    GLint read = 0, write = 0, tex = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_READ_BUFFER_BINDING, &read);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &write);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &tex);
    GLuint replacement = 0, replacement_texture = 0;
    while (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {}
    ::glGenBuffers(1, &replacement);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, replacement);
    {
        CacheCpuTimer timer(timing.grow_allocation_us);
        ::Slic3r::GUI::paint_compute::BufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(bytes), nullptr, GL_DYNAMIC_DRAW);
        gpu_paint_track_buffer_allocation("page_cache.display_growth", replacement, bytes);
    }
    bool okay = replacement && ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
    if (okay) {
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, buffer);
        {
            CacheCpuTimer timer(timing.grow_copy_us);
            ::Slic3r::GUI::paint_compute::CopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0,
                static_cast<GLsizeiptr>(resident_bytes));
        }
        ::glGenTextures(1, &replacement_texture);
        ::glBindTexture(GL_TEXTURE_BUFFER, replacement_texture);
        ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, replacement);
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
        okay = replacement_texture && ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
    }
    const GLuint old_buffer = buffer, old_texture = texture;
    if (okay) {
        buffer = replacement; texture = replacement_texture;
        slots.swap(expanded);
        cached_block_capacity = capacity;
        resident_bytes = bytes;
        draw_reserve_blocks = archive_draw_reserve(*archive, capacity);
        invalidate_draw_plan();
    }
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, okay && GLuint(read) == old_buffer ? buffer : GLuint(read));
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, okay && GLuint(write) == old_buffer ? buffer : GLuint(write));
    ::glBindTexture(GL_TEXTURE_BUFFER, okay && GLuint(tex) == old_texture ? texture : GLuint(tex));
    if (okay) {
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &old_texture);
        gpu_paint_track_buffer_retirement(old_buffer);
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &old_buffer);
    } else {
        if (replacement_texture) ::Slic3r::GUI::paint_compute::DeleteTextures(1, &replacement_texture);
        gpu_paint_track_buffer_retirement(replacement);
        if (replacement) ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &replacement);
        while (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {}
    }
    return okay;
}

bool GpuPaintWorkingPageCache::ensure(const BlockSet& needed)
{
    BlockList ordered(needed.begin(), needed.end());
    std::sort(ordered.begin(), ordered.end());
    return ensure_sorted(ordered);
}

bool GpuPaintWorkingPageCache::ensure_sorted(const BlockList& needed)
{
    CacheCpuTimer ensure_timer(timing.ensure_us);
    ++timing.ensure_calls;
    if (failed || !buffer || needed.size() > slots.size()) return false;
    if (std::all_of(needed.begin(), needed.end(), [&](uint32_t b) {
            return b < block_slots.size() && block_slots[b] != invalid;
        })) {
        ++timing.resident_hits;
        return true; // No GL calls on a fully resident draw-plan hit.
    }
    if (last_draw_fence) {
        const GLenum status = ::Slic3r::GUI::paint_compute::ClientWaitSync(last_draw_fence, 0u, 0u);
        if (status == GL_TIMEOUT_EXPIRED) ++timing.consumer_pending_on_upload;
        else if (status == GL_WAIT_FAILED) ++timing.consumer_poll_failed;
        else ++timing.consumer_ready_on_upload;
        // Measurement only. Same-context GL ordering still protects consumers;
        // no busy wait, flush, orphan, or unsynchronized overwrite is introduced.
        ::Slic3r::GUI::paint_compute::DeleteSync(last_draw_fence); last_draw_fence = nullptr;
    }
    static const bool batch_enabled = [] {
        const char* flag = std::getenv("CREALITY_GPU_PAINT_PAGE_UPLOAD_BATCH");
        return !flag || std::strcmp(flag, "0") != 0;
    }();
    constexpr size_t staging_pages = 12u * kGpuPaintArchivePagesPerBlock; // 3.75 MiB max/cache
    bool batch = batch_enabled && needed.size() > 1u;
    if (batch && upload_staging.empty() && display_segment &&
        surface_paint_host_memory_scope() == nullptr) {
        const auto previous_rejections = surface_paint_host_memory_thread_rejections();
        try {
            upload_staging.resize(48u * kGpuPaintArchivePagesPerBlock); // 15 MiB, charged to the same hard budget.
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_upload_staging result=allocated buffer_id=" << buffer
                    << " bytes=" << upload_staging_bytes() << " host_budgeted=1";
            });
        } catch (const std::bad_alloc&) {
            // Optional display batching must not poison the legacy fallback.
            surface_paint_host_memory_thread_rejections() = previous_rejections;
        }
    }
    if (batch && upload_staging.empty()) {
        try {
            upload_staging.resize(staging_pages);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_upload_staging result=allocated buffer_id=" << buffer
                    << " bytes=" << upload_staging_bytes() << " host_budgeted=1";
            });
        }
        catch (const std::bad_alloc&) { batch = false; ++timing.upload_batch_fallbacks; }
    }
    const uint64_t map_offset = archive->source_root_count + uint64_t(root_capacity) * 5u;
    const uint64_t payload_offset = map_offset + block_directory_capacity;
    GLint previous = 0;
    {
        CacheCpuTimer timer(timing.gl_setup_finish_us);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &previous);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, buffer);
    }
    bool okay = true;
    bool payload_unavailable = false;
    uint32_t unavailable_block = invalid;
    uint32_t directory_first = invalid, directory_last = 0u, run_slot = 0u;
    size_t run_pages = 0u;
    const auto mark_directory = [&](uint32_t b) {
        directory_first = std::min(directory_first, b); directory_last = std::max(directory_last, b);
    };
    const auto flush_upload = [&] {
        if (!run_pages) return;
        CacheCpuTimer timer(timing.payload_call_us);
        const uint64_t bytes = run_pages * sizeof(GpuPaintArchivePage);
        ++timing.payload_calls;
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_COPY_WRITE_BUFFER,
            static_cast<GLintptr>((payload_offset + uint64_t(run_slot) * kGpuPaintArchiveBlockWords) * 4u),
            static_cast<GLsizeiptr>(bytes), upload_staging.data());
        gpu_paint_track_buffer_transfer(buffer, bytes, 0u);
        run_pages = 0u;
    };
    uint32_t slot = 0;
    for (uint32_t b : needed) {
        if (!archive->has_block(b)) { okay = false; break; }
        if (block_slots[b] != invalid) continue;
        const auto owner = [&] {
            CacheCpuTimer timer(timing.block_load_us);
            ++timing.loaded_blocks;
            return archive->load_block(b);
        }();
        if (!owner) {
            okay = false; payload_unavailable = true; unavailable_block = b; break;
        }
        const auto& payload = *owner;
        if (payload.size() > kGpuPaintArchivePagesPerBlock) { okay = false; break; }
        while (slot < slots.size() && slots[slot] != invalid &&
               std::binary_search(needed.begin(), needed.end(), slots[slot])) ++slot;
        if (slot == slots.size()) { okay = false; break; }
        if (slots[slot] != invalid) {
            const uint32_t retired = slots[slot];
            block_slots[retired] = invalid;
            if (batch) mark_directory(retired);
            else {
                CacheCpuTimer timer(timing.directory_call_us);
                ++timing.directory_calls;
                ::Slic3r::GUI::paint_compute::BufferSubData(GL_COPY_WRITE_BUFFER, static_cast<GLintptr>((map_offset + retired) * 4u), 4, &invalid);
            }
            ++eviction_count;
        }
        if (batch) {
            // Never upload padding or read outside a short tail block. A gap
            // in destination slots or a short predecessor starts a new run.
            if (run_pages && (run_pages % kGpuPaintArchivePagesPerBlock != 0u ||
                uint64_t(run_slot) * kGpuPaintArchivePagesPerBlock + run_pages !=
                    uint64_t(slot) * kGpuPaintArchivePagesPerBlock ||
                run_pages + payload.size() > upload_staging.size())) flush_upload();
            if (!run_pages) run_slot = slot;
            {
                CacheCpuTimer timer(timing.upload_staging_us);
                std::copy(payload.begin(), payload.end(), upload_staging.begin() + run_pages);
                timing.staged_bytes += payload.size() * sizeof(GpuPaintArchivePage);
            }
            run_pages += payload.size();
        } else {
            CacheCpuTimer timer(timing.payload_call_us);
            ++timing.payload_calls;
            ::Slic3r::GUI::paint_compute::BufferSubData(GL_COPY_WRITE_BUFFER,
                static_cast<GLintptr>((payload_offset + uint64_t(slot) * kGpuPaintArchiveBlockWords) * 4u),
                static_cast<GLsizeiptr>(payload.size() * sizeof(GpuPaintArchivePage)), payload.data());
            gpu_paint_track_buffer_transfer(buffer, payload.size() * sizeof(GpuPaintArchivePage), 0u);
        }
        if (batch) mark_directory(b);
        else {
            CacheCpuTimer timer(timing.directory_call_us);
            ++timing.directory_calls;
            ::Slic3r::GUI::paint_compute::BufferSubData(GL_COPY_WRITE_BUFFER, static_cast<GLintptr>((map_offset + b) * 4u), 4, &slot);
        }
        slots[slot] = b; block_slots[b] = slot;
        uploaded_bytes += payload.size() * sizeof(GpuPaintArchivePage);
    }
    flush_upload();
    if (batch && directory_first != invalid) {
        CacheCpuTimer timer(timing.directory_call_us);
        ++timing.directory_calls;
        // No draw/compute may run inside ensure(). Publish all retired/new
        // mappings together only after the corresponding payload commands.
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_COPY_WRITE_BUFFER,
            static_cast<GLintptr>((map_offset + directory_first) * 4u),
            static_cast<GLsizeiptr>(uint64_t(directory_last - directory_first + 1u) * 4u),
            block_slots.data() + directory_first);
    }
    GLenum upload_error = GL_NO_ERROR;
    {
        CacheCpuTimer timer(timing.gl_setup_finish_us);
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
        upload_error = ::Slic3r::GUI::paint_compute::GetError();
        okay = upload_error == GL_NO_ERROR && okay;
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, static_cast<GLuint>(previous));
    }
    // A CPU miss happens before that block's slot is changed. Successful
    // preceding uploads and their directory were flushed above, so the cache
    // remains coherent. Do not permanently poison the committed source for a
    // recoverable host allocation failure. Actual GL/layout failures stay fatal.
    if (!okay && payload_unavailable && upload_error == GL_NO_ERROR) {
        const auto memory = surface_paint_host_memory().stats();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_cache_load result=payload_unavailable"
                << " block=" << unavailable_block << " buffer_id=" << buffer
                << " mapping_preserved=1 host_used_bytes=" << memory.used_bytes
                << " host_limit_bytes=" << memory.limit_bytes
                << " host_last_rejected_bytes=" << memory.rejected_bytes;
        });
        return false;
    }
    if (!okay) {
        std::fill(slots.begin(), slots.end(), invalid);
        std::fill(block_slots.begin(), block_slots.end(), invalid);
        failed = true; // Never reuse a possibly incomplete GPU mapping.
    }
    return okay;
}

void GpuPaintWorkingPageCache::note_draw_submitted()
{
    if (active_display_segment != 0u && active_display_segment <= display_segments.size()) {
        auto& segment = display_segments[active_display_segment - 1u];
        if (segment != nullptr) segment->note_draw_submitted();
        return;
    }
    if (!gpu_paint_memory_trace_enabled()) return;
    if (last_draw_fence) ::Slic3r::GUI::paint_compute::DeleteSync(last_draw_fence);
    last_draw_fence = ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
}
} // namespace Slic3r::GUI
