#include "../Compute/ComputeBackend.hpp"
#include "PagedStoreResidency.hpp"
#include "../Archive/CanonicalPageSource.hpp"
#include "../Policy/MemoryBudget.hpp"
#include "../Working/WorkingCacheGrowthPolicy.hpp"
#include "../Diagnostics/MemoryDiagnostics.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <array>
#include <cassert>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <utility>

namespace Slic3r::GUI {
namespace {
using Status = GpuPaintPagedStoreResidencyStatus;
using RuntimeStatus = GpuPaintPersistentHierarchyRuntimeStatus;
constexpr uint32_t kSourcePages = 1u;
constexpr uint32_t kEmptyLocalPages = 1u;
constexpr uint32_t kEmptyLocalRoots = 1u;
// A committed display archive below this size is cheap to keep resident. Larger
// archives use budgeted display segments when the device can admit them; the
// primary 192-block cache remains bounded for working/COW operations.
constexpr uint64_t kDisplayAdaptiveCacheByteLimit = 512ull << 20u;

bool add_bytes(uint64_t bytes, uint64_t& total)
{
    if (bytes > UINT64_MAX - total) return false;
    total += bytes;
    return true;
}

// These APIs may run between ordinary draws. Restore the program and indexed
// SSBO ranges as well as generic bindings, rather than leaving a compute setup
// behind for a renderer that has cached its current shader.
struct Bindings {
    GLint program = 0, generic = 0, texture = 0;
    std::array<GLint, 4> ssbo {};
    std::array<GLint64, 4> start {}, size {};
    Bindings()
    {
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_CURRENT_PROGRAM, &program);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &texture);
        for (GLuint i = 0; i < ssbo.size(); ++i) {
            ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, i, &ssbo[i]);
            ::Slic3r::GUI::paint_compute::GetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, i, &start[i]);
            ::Slic3r::GUI::paint_compute::GetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, i, &size[i]);
        }
    }
    ~Bindings()
    {
        for (GLuint i = 0; i < ssbo.size(); ++i) {
            if (ssbo[i] != 0 && size[i] > 0)
                ::Slic3r::GUI::paint_compute::BindBufferRange(GL_SHADER_STORAGE_BUFFER, i, GLuint(ssbo[i]),
                    GLintptr(start[i]), GLsizeiptr(size[i]));
            else
                ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, i, GLuint(ssbo[i]));
        }
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, GLuint(generic));
        ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(texture));
        ::Slic3r::GUI::paint_compute::UseProgram(GLuint(program));
    }
};

bool create_buffer(GLuint& buffer, uint64_t bytes, const void* data)
{
    if (!bytes || bytes > uint64_t(std::numeric_limits<GLsizeiptr>::max())) return false;
    ::glGenBuffers(1, &buffer);
    if (!buffer) return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferData(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(bytes), data, GL_DYNAMIC_DRAW);
    gpu_paint_track_buffer_allocation("paged.metadata", buffer, bytes);
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

bool store_source_matches(const GpuPaintPagedStoreResidencyRequest& request)
{
    const auto& archive = request.archive;
    if (!archive || !archive->canonical_source ||
        !archive->canonical_source->matches_archive(*archive) ||
        archive->source_page_capacity != kSourcePages ||
        archive->source_root_count != request.root_count)
        return false;
    const auto& receipt = archive->canonical_source->receipt();
    return receipt.valid() && receipt.identity() == request.identity &&
        receipt.snapshot().default_state == request.default_state &&
        (!request.receipt.valid() ||
         request.receipt.hierarchy_shared() == receipt.hierarchy_shared());
}

bool page_source_matches(const GpuPaintPagedStoreResidencyRequest& request)
{
    const auto& baseline = request.page_baseline;
    const auto& archive = request.archive;
    return baseline.valid() && archive != nullptr &&
        baseline.archive == archive && baseline.revision == request.revision &&
        baseline.root_count == request.root_count &&
        baseline.default_state == request.default_state &&
        archive->source_page_capacity == kSourcePages &&
        archive->source_root_count == request.root_count &&
        archive->page_semantic_tree != nullptr &&
        archive->page_semantic_tree->identity == baseline.semantic_identity &&
        (!baseline.compatibility_identity_available ||
         request.identity == baseline.compatibility_identity);
}

bool source_matches(const GpuPaintPagedStoreResidencyRequest& request)
{
    // A non-empty Page tuple is an explicit request for the Page-authority
    // path. Never silently reinterpret a malformed tuple as a Store request.
    if (request.page_baseline.version != 0u)
        return page_source_matches(request);
    return store_source_matches(request);
}
} // namespace

GpuPaintPagedStoreResidency::~GpuPaintPagedStoreResidency()
{
    if (m_abandoned) return;
    assert(owner_thread_matches() && "paged residency must be destroyed on its GL owner thread");
    if (owner_thread_matches()) (void)release();
}

bool GpuPaintPagedStoreResidency::owner_thread_matches() const noexcept
{
    return !m_owner_thread_bound || m_owner_thread == std::this_thread::get_id();
}

bool GpuPaintPagedStoreResidency::stage(const GpuPaintPagedStoreResidencyRequest& request) noexcept
{
    if (m_abandoned || m_status != Status::Empty || !owner_thread_matches()) return false;
    m_owner_thread = std::this_thread::get_id();
    m_owner_thread_bound = true;
    m_started_us = PaintProfiling::timestamp_us();
    const bool page_request = request.page_baseline.valid();
    if (request.page_baseline.version != 0u && !page_request) {
        m_revision = request.revision;
        reject("invalid_page_baseline");
        return false;
    }
    m_revision = request.revision;
    m_identity = page_request ?
        request.page_baseline.compatibility_identity : request.identity;
    m_semantic_identity = page_request ?
        request.page_baseline.semantic_identity :
        GpuPaintPageSemanticIdentityV2 {};
    if (!paint_compute::available() || request.publish_program == 0u || request.working_program == 0u ||
        request.root_count == 0u || request.budget_bytes == 0u ||
        request.external_resident_bytes > request.budget_bytes ||
        (!page_request &&
         (m_identity.identity_version !=
              kSurfacePaintSparseStructuralHashVersion ||
          m_identity.visible_hash == 0u ||
          m_identity.structure_hash == 0u)) ||
        (page_request &&
         (request.page_baseline.revision != request.revision ||
          request.page_baseline.root_count != request.root_count ||
          request.page_baseline.default_state != request.default_state)) ||
        !surface_paint_hierarchy_state_is_valid(request.default_state)) {
        reject("invalid_request");
        return false;
    }
    try {
        if (m_canonical_store_shadow_owner == nullptr)
            m_canonical_store_shadow_owner =
                std::make_shared<GpuPaintCanonicalStoreOwner>();
        m_request = request;
        m_request.identity = m_identity;
        if (page_request && m_request.archive == nullptr)
            m_request.archive = request.page_baseline.archive;
        m_budget_bytes = request.budget_bytes;
        m_status = Status::Pending;
        m_renderer_qualified = true;
        if (m_request.archive) return stage_gpu_private();
        if (!request.receipt.valid() || request.receipt.identity() != request.identity ||
            request.receipt.snapshot().default_state != request.default_state) {
            reject("receipt_mismatch");
            return false;
        }
        // No runtime/GL owner enters this worker. std::promise's future never
        // joins a producer on destruction; cancelled revisions cannot stall a
        // close/Undo while an immutable CPU index finishes in the background.
        std::promise<std::shared_ptr<const GpuPaintWorkingPageArchive>> promise;
        m_prepare = promise.get_future();
        m_prepare_cancel = std::make_shared<std::atomic<bool>>(false);
        m_prepare_done = std::make_shared<std::atomic<bool>>(false);
        auto done = m_prepare_done;
        auto receipt = request.receipt;
        auto cancel = m_prepare_cancel;
        const uint32_t roots = request.root_count;
        std::thread([receipt = std::move(receipt), roots, cancel, done,
                     promise = std::move(promise)]() mutable {
            std::shared_ptr<const GpuPaintWorkingPageArchive> archive;
            try {
                if (!cancel->load(std::memory_order_relaxed))
                    archive = CanonicalPageSource::create(receipt, roots, kSourcePages, cancel.get());
                if (cancel->load(std::memory_order_relaxed)) archive.reset();
            } catch (...) { archive.reset(); }
            receipt = {};
            try { promise.set_value(std::move(archive)); } catch (...) {}
            archive.reset();
            done->store(true, std::memory_order_release);
        }).detach();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_paged_store_residency result=cpu_index_pending"
                << " stroke_id=" << m_revision.stroke_id
                << " commit_revision=" << m_revision.commit_revision
                << " explicit_node_count=" << m_identity.explicit_node_count
                << " policy=canonical_paged_store_v1 gui_node_scan=0";
        });
        return true;
    } catch (...) {
        reject("cpu_prepare_failed");
        return false;
    }
}

bool GpuPaintPagedStoreResidency::stage_gpu_private() noexcept
{
    if (!owner_thread_matches() || !source_matches(m_request)) {
        reject("canonical_archive_mismatch");
        return false;
    }
    try {
        const bool page_authority_baseline =
            m_request.page_baseline.valid();
        if (page_authority_baseline) {
            m_page_receipt_owner = m_request.page_baseline.receipt;
            m_semantic_identity =
                m_request.page_baseline.semantic_identity;
        } else {
            GpuPaintCanonicalPageReceipt page_receipt;
            if (!GpuPaintCanonicalPageReceipt::prepare_store_projection(
                    m_request.archive, m_request.receipt,
                    m_request.revision, m_request.identity,
                    m_request.root_count, m_request.default_state,
                    page_receipt)) {
                reject("canonical_page_receipt_mismatch");
                return false;
            }
            m_page_receipt_owner =
                std::make_shared<GpuPaintCanonicalPageReceipt>(
                    std::move(page_receipt));
        }
        if (m_page_receipt_owner == nullptr &&
            !page_authority_baseline) {
            reject("canonical_page_receipt_owner");
            return false;
        }
        if (!m_semantic_identity.valid() &&
            m_page_receipt_owner != nullptr)
            m_semantic_identity =
                m_page_receipt_owner->page_semantic_identity();
        const auto& archive = m_request.archive;
        const uint64_t block_count = archive->blocks.size();
        const uint64_t roots = std::max<size_t>(1u, archive->roots.size());
        if (roots > m_request.root_count || block_count > (UINT32_MAX - 2u) / kGpuPaintArchivePagesPerBlock) {
            reject("virtual_page_range");
            return false;
        }
        m_parent_pages = static_cast<uint32_t>(std::max<uint64_t>(
            1u, block_count * kGpuPaintArchivePagesPerBlock));
        const uint64_t root_directory_bytes = uint64_t(m_request.root_count) * sizeof(uint32_t);
        const uint64_t local_payload_bytes = root_directory_bytes + 20u + sizeof(GpuPaintArchivePage);
        m_local_bytes = sizeof(GpuPaintPersistentHierarchyGpuHeader) + local_payload_bytes;
        const uint64_t base_bytes = sizeof(GpuPaintPersistentHierarchyGpuHeader) +
            sizeof(GpuPaintPersistentHierarchyRoot) + sizeof(GpuPaintSparseChildBlock) +
            sizeof(GpuPaintSparsePoolSlot);
        GLint64 max_block_bytes = 0;
        GLint max_texels = 0;
        ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_block_bytes);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
        if (max_block_bytes <= 0 || max_texels <= 0 ||
            ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
            reject("driver_buffer_limit");
            return false;
        }
        const uint64_t block_payload_bytes =
            uint64_t(kGpuPaintArchiveBlockWords) * sizeof(uint32_t);
        const uint32_t bounded_capacity = std::min<uint32_t>(
            GpuPaintWorkingPageCache::capacity_blocks,
            static_cast<uint32_t>(block_count));
        const uint64_t one_block_cache_bytes =
            GpuPaintWorkingPageCache::estimate_resident_bytes(
                *archive, block_count == 0u ? 0u : 1u);
        const uint64_t cache_metadata_bytes = block_count == 0u ?
            one_block_cache_bytes :
            one_block_cache_bytes - block_payload_bytes;
        const auto reusable_cache = m_request.reusable_page_cache;
        const bool exact_cache_reuse = reusable_cache != nullptr &&
            reusable_cache->archive == archive;
        const bool incremental_cache_reuse = reusable_cache != nullptr &&
            !exact_cache_reuse && reusable_cache->archive != nullptr &&
            archive->checkpoint_base.lock() == reusable_cache->archive;
        const bool cache_reused = exact_cache_reuse || incremental_cache_reuse;
        // An incremental successor is allowed to inherit a root directory
        // sized for the full source mesh even when its sparse archive currently
        // contains fewer painted roots. create_incremental() validates that
        // layout and patches the appended roots; comparing capacity to the
        // successor's live root count would reject valid Page Receipt commits.
        if (cache_reused &&
            (reusable_cache->failed || reusable_cache->buffer == 0u ||
             reusable_cache->texture == 0u ||
             reusable_cache->resident_bytes == 0u ||
             (exact_cache_reuse &&
              (reusable_cache->block_directory_capacity < block_count ||
               reusable_cache->archive != archive)) ||
             (incremental_cache_reuse &&
              (reusable_cache->archive->source_root_count != archive->source_root_count ||
               archive->roots.size() < reusable_cache->archive->roots.size())))) {
            reject("reusable_cache_mismatch");
            return false;
        }
        uint32_t cache_capacity = exact_cache_reuse ?
            reusable_cache->cached_block_capacity : bounded_capacity;
        if (incremental_cache_reuse)
            cache_capacity = std::min<uint32_t>(
                static_cast<uint32_t>(std::min<size_t>(
                    archive->blocks.size(), std::numeric_limits<uint32_t>::max())),
                std::max(reusable_cache->cached_block_capacity,
                         bounded_capacity));
        // Prefer a fully resident display archive for small/medium models.
        // Keep the decision local to this immutable Store attempt so a failed
        // larger allocation simply falls back to the historical bounded size.
        const uint64_t full_payload_bytes = block_count * block_payload_bytes;
        const uint64_t full_cache_bytes =
            GpuPaintWorkingPageCache::estimate_resident_bytes(
                *archive, static_cast<uint32_t>(block_count));
        const bool full_cache_size_valid = full_cache_bytes != 0u;
        uint64_t external_and_fixed_bytes = m_request.external_resident_bytes;
        const bool fixed_size_valid = add_bytes(m_local_bytes, external_and_fixed_bytes) &&
            add_bytes(base_bytes, external_and_fixed_bytes) &&
            add_bytes(cache_metadata_bytes, external_and_fixed_bytes);
        if (!cache_reused && full_cache_size_valid && fixed_size_valid &&
            full_payload_bytes <= kDisplayAdaptiveCacheByteLimit &&
            cache_metadata_bytes <= uint64_t(max_block_bytes) &&
            cache_metadata_bytes / sizeof(uint32_t) <= uint64_t(max_texels)) {
            const uint64_t available =
                m_budget_bytes > external_and_fixed_bytes ?
                    m_budget_bytes - external_and_fixed_bytes : 0u;
            const uint64_t budget_capacity = available / block_payload_bytes;
            const uint64_t driver_cache_bytes = std::min<uint64_t>(
                uint64_t(max_block_bytes), uint64_t(max_texels) * sizeof(uint32_t));
            const uint64_t driver_capacity = driver_cache_bytes > cache_metadata_bytes ?
                (driver_cache_bytes - cache_metadata_bytes) / block_payload_bytes : 0u;
            const uint64_t adaptive_capacity = std::min<uint64_t>(
                block_count, std::min(budget_capacity, driver_capacity));
            if (adaptive_capacity > cache_capacity)
                cache_capacity = static_cast<uint32_t>(adaptive_capacity);
        }
        if (cache_capacity == 0u ||
            (!cache_reused && cache_capacity > block_count))
            cache_capacity = bounded_capacity;
        uint64_t cache_bytes = exact_cache_reuse ?
            reusable_cache->resident_bytes :
            GpuPaintWorkingPageCache::estimate_resident_bytes(
                *archive, cache_capacity);
        uint64_t allocation_bytes = m_local_bytes;
        if (!add_bytes(cache_bytes, allocation_bytes) || !add_bytes(base_bytes, allocation_bytes) ||
            !gpu_paint_persistent_hierarchy_admit_peak_residency(
                m_request.external_resident_bytes, allocation_bytes, m_budget_bytes, m_peak_bytes)) {
            reject("residency_budget");
            return false;
        }
        Bindings bindings;
        if (local_payload_bytes > uint64_t(max_block_bytes) || cache_bytes > uint64_t(max_block_bytes) ||
            local_payload_bytes / sizeof(uint32_t) > uint64_t(max_texels) ||
            cache_bytes / sizeof(uint32_t) > uint64_t(max_texels)) {
            reject("driver_buffer_limit");
            return false;
        }
        SurfacePaintHierarchySnapshot empty;
        empty.default_state = m_request.default_state;
        GpuPaintPersistentHierarchyEncodeOptions encode;
        encode.facet_count = m_request.root_count;
        encode.page_capacity = kSourcePages;
        encode.allocator_epoch = 1u;
        encode.working_revision = m_revision.commit_revision;
        encode.allow_implicit_default_roots = true;
        GpuPaintPersistentHierarchyImage image;
        GpuPaintPersistentHierarchyImageReport image_report;
        if (gpu_paint_encode_persistent_hierarchy_image(empty, encode, image, image_report) !=
            GpuPaintPersistentHierarchyImageStatus::Success) {
            reject("implicit_base_encode");
            return false;
        }
        uint64_t base_external_bytes = m_request.external_resident_bytes;
        if (!add_bytes(m_local_bytes, base_external_bytes) ||
            !add_bytes(cache_bytes, base_external_bytes)) {
            reject("residency_budget");
            return false;
        }
        GpuPaintPersistentHierarchyStageOptions options;
        options.budget_bytes = m_budget_bytes;
        options.reserve_replacement = false;
        options.external_resident_bytes = base_external_bytes;
        GpuPaintPersistentHierarchyRuntimeReport report;
        if (gpu_paint_persistent_hierarchy_stage_candidate(
                m_base, image, m_request.publish_program, options, report) != RuntimeStatus::Success ||
            !gpu_paint_persistent_hierarchy_set_renderer_qualification(
                m_base, m_revision.mesh_revision, m_revision.domain_revision,
                image.working_revision, image.allocator_epoch, image.logical_hash, image.wire_hash)) {
            reject("implicit_base_stage");
            return false;
        }
        m_base_logical_hash = image.logical_hash;
        m_base_wire_hash = image.wire_hash;
        auto& header = m_expected_header;
        header = gpu_paint_persistent_hierarchy_make_gpu_header(
            image, GpuPaintPersistentHierarchyPublicationState::Ready);
        header.page_capacity = kSourcePages + m_parent_pages + kEmptyLocalPages;
        const uint64_t baseline_visible_hash =
            page_authority_baseline ?
                m_semantic_identity.visible_hash : m_identity.visible_hash;
        header.logical_hash_lo = uint32_t(baseline_visible_hash);
        header.logical_hash_hi = uint32_t(baseline_visible_hash >> 32u);
        header.free_base = kSourcePages + m_parent_pages;
        header.free_count = kEmptyLocalPages;
        header.allocation_count = header.allocation_cursor = header.reserved2 = 0u;
        if (!create_buffer(m_header_ssbo, sizeof(header), &header) ||
            !create_buffer(m_local_ssbo, local_payload_bytes, nullptr)) {
            reject("local_create");
            return false;
        }
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, m_local_ssbo);
        const uint32_t invalid = UINT32_MAX;
        ::Slic3r::GUI::paint_compute::ClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, 0,
            GLsizeiptr(root_directory_bytes), GL_RED_INTEGER, GL_UNSIGNED_INT, &invalid);
        ::glGenTextures(1, &m_local_tbo);
        ::glBindTexture(GL_TEXTURE_BUFFER, m_local_tbo);
        ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, m_local_ssbo);
        if (m_local_tbo == 0u || ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
            reject("local_directory_upload");
            return false;
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_paged_cache_admission stroke_id=" << m_revision.stroke_id
                << " commit_revision=" << m_revision.commit_revision
                << " archive_blocks=" << block_count
                << " max_root_blocks=" << archive->max_root_block_references
                << " selected_cache_blocks=" << cache_capacity
                << " bounded_cache_blocks=" << bounded_capacity
                << " partial_root_limit_blocks=" << cache_capacity / 2u
                << " cache_bytes=" << cache_bytes << " full_payload_bytes=" << full_payload_bytes
                << " adaptive_payload_limit_bytes=" << kDisplayAdaptiveCacheByteLimit
                << " driver_block_limit_bytes=" << max_block_bytes
                << " driver_texel_limit=" << max_texels
                << " peak_resident_bytes=" << m_peak_bytes << " budget_bytes=" << m_budget_bytes
                << " reuse_mode=" << (exact_cache_reuse ? "exact" : incremental_cache_reuse ? "incremental" : "none");
        });
        bool cache_ready = false;
        bool incremental_admitted = false;
        uint64_t incremental_peak = 0u;
        if (incremental_cache_reuse) {
            const uint64_t metadata_words = cache_metadata_bytes / sizeof(uint32_t);
            const uint64_t directory_words = std::max<uint64_t>(1u, archive->blocks.size());
            const uint64_t fixed_words = uint64_t(archive->source_root_count) + directory_words;
            const uint64_t fresh_root_capacity = metadata_words >= fixed_words ?
                (metadata_words - fixed_words) / 5u : 0u;
            const uint64_t patch_bytes = GpuPaintWorkingPageCache::incremental_scratch_bytes(*archive);
            // The retained predecessor and the private successor already occur
            // in m_peak_bytes. Incremental construction adds one temporary SSBO.
            // A fresh cache needs neither that scratch nor inherited capacities.
            const bool patch_peak_admitted = gpu_paint_working_cache_incremental_peak_fits(
                m_peak_bytes, patch_bytes, m_budget_bytes, uint64_t(max_block_bytes), incremental_peak);
            const bool metadata_inheritance_admitted =
                reusable_cache->cached_block_capacity <= cache_capacity &&
                reusable_cache->root_capacity <= fresh_root_capacity;
            incremental_admitted = metadata_inheritance_admitted && patch_peak_admitted;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_cache_incremental_admission scope=paged_store"
                    << " persistent_peak_bytes=" << m_peak_bytes
                    << " scratch_bytes=" << patch_bytes << " peak_bytes=" << incremental_peak
                    << " budget_bytes=" << m_budget_bytes
                    << " patch_buffer_limit_bytes=" << max_block_bytes
                    << " metadata_inheritance_admitted=" << metadata_inheritance_admitted
                    << " admitted=" << incremental_admitted;
            });
        }
        if (exact_cache_reuse) {
            m_cache = reusable_cache;
            m_request.reusable_page_cache.reset();
            cache_ready = m_cache->archive == archive &&
                m_cache->resident_bytes == cache_bytes &&
                !m_cache->failed;
        } else if (incremental_cache_reuse && incremental_admitted) {
            m_peak_bytes = std::max(m_peak_bytes, incremental_peak);
            m_cache = std::make_shared<GpuPaintWorkingPageCache>();
            cache_ready = m_cache->create_incremental(
                archive, *reusable_cache, m_request.working_program,
                m_header_ssbo, cache_capacity) &&
                m_cache->resident_bytes == cache_bytes;
            if (cache_ready) {
                m_incremental_source_cache = reusable_cache;
                m_request.reusable_page_cache.reset();
            }
        } else {
            m_cache = std::make_shared<GpuPaintWorkingPageCache>();
            cache_ready = m_cache->create(
                archive, m_request.working_program, m_header_ssbo,
                cache_capacity) && m_cache->resident_bytes == cache_bytes;
            if (cache_ready) {
                // Fresh construction borrows no predecessor GL names. The old
                // published owner and this call's local reference remain intact.
                m_request.reusable_page_cache.reset();
            }
        }
        if (!exact_cache_reuse && !cache_ready) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_paged_cache_admission result=retry_bounded"
                    << " stroke_id=" << m_revision.stroke_id
                    << " failed_mode=" << (incremental_cache_reuse && incremental_admitted ? "incremental" : "fresh")
                    << " archive_blocks=" << block_count
                    << " max_root_blocks=" << archive->max_root_block_references
                    << " previous_cache_blocks=" << cache_capacity
                    << " fallback_cache_blocks=" << bounded_capacity
                    << " expected_bytes=" << cache_bytes
                    << " actual_bytes=" << (m_cache ? m_cache->resident_bytes : 0u);
            });
            // Driver allocation failure is not an authority failure. Release
            // the private large cache attempt and retain the proven bounded
            // path; the immutable archive and Store receipt are unchanged.
            // The predecessor remains owned by the published residency. The
            // candidate must drop its borrowed reference before fallback so a
            // failed incremental attempt cannot extend the old GL lifetime.
            m_request.reusable_page_cache.reset();
            m_cache.reset();
            m_cache = std::make_shared<GpuPaintWorkingPageCache>();
            cache_capacity = bounded_capacity;
            cache_bytes = GpuPaintWorkingPageCache::estimate_resident_bytes(
                *archive, cache_capacity);
            cache_ready = m_cache->create(
                archive, m_request.working_program, m_header_ssbo,
                cache_capacity) && m_cache->resident_bytes == cache_bytes;
        }
        if (!cache_ready) {
            reject("cache_create");
            return false;
        }
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT |
                          GL_TEXTURE_FETCH_BARRIER_BIT);
        m_metadata_fence = ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
        if (m_metadata_fence == nullptr || ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
            reject("metadata_fence");
            return false;
        }
        ::Slic3r::GUI::paint_compute::Flush();
        m_status = Status::Pending;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_paged_store_residency result=metadata_pending"
                << " stroke_id=" << m_revision.stroke_id
                << " commit_revision=" << m_revision.commit_revision
                << " root_count=" << m_request.root_count << " archive_roots=" << archive->roots.size()
                << " archive_blocks=" << archive->blocks.size()
                << " cache_blocks=" << cache_capacity
                << " cache_reused="
                << PaintProfiling::bool_flag(exact_cache_reuse || m_incremental_source_cache != nullptr)
                << " cache_reuse_mode="
                << (exact_cache_reuse ? "exact" :
                    m_incremental_source_cache != nullptr ? "incremental" : "none")
                << " incremental_cache_eligible=" << incremental_cache_reuse
                << " incremental_peak_admitted=" << incremental_admitted
                << " cache_full_resident=" << PaintProfiling::bool_flag(
                    cache_capacity == block_count)
                << " resident_bytes=" << resident_bytes() << " peak_resident_bytes=" << m_peak_bytes
                << " budget_bytes=" << m_budget_bytes
                << " policy=canonical_paged_store_v1 full_image_upload=0 page_payload_upload=0"
                << " canonical_page_receipt="
                << (page_authority_baseline ?
                    "page_authority_v2" : "store_projection_v1")
                << " page_baseline_without_cpu_store="
                << PaintProfiling::bool_flag(page_authority_baseline)
                << " authority_eligible="
                << PaintProfiling::bool_flag(
                       m_page_receipt_owner != nullptr &&
                       m_page_receipt_owner->authority_eligible());
        });
        return true;
    } catch (...) {
        reject("metadata_exception");
        return false;
    }
}

GpuPaintPagedStoreResidencyStatus GpuPaintPagedStoreResidency::poll() noexcept
{
    if (!owner_thread_matches()) return Status::Rejected;
    if (m_status != Status::Pending) return m_status;
    try {
        if (m_prepare.valid()) {
            if (m_prepare.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return Status::Pending;
            m_request.archive = m_prepare.get();
            m_prepare_cancel.reset();
            if (!stage_gpu_private()) return m_status;
            return Status::Pending;
        }
        if (!m_metadata_fence) { reject("missing_metadata_fence"); return m_status; }
        const GLenum waited = ::Slic3r::GUI::paint_compute::ClientWaitSync(m_metadata_fence, 0u, 0u);
        if (waited == GL_TIMEOUT_EXPIRED) return Status::Pending;
        if (waited != GL_ALREADY_SIGNALED && waited != GL_CONDITION_SATISFIED) {
            reject("metadata_wait"); return m_status;
        }
        // A reused terminal cache remains shared until the atomic renderer
        // pointer swap. Re-prove its exact immutable archive and live GL names
        // after the fence; a concurrent working-cache failure may never be
        // installed as a Ready residency.
        if (!m_cache || m_cache->failed || m_cache->buffer == 0u ||
            m_cache->texture == 0u ||
            m_cache->archive != m_request.archive) {
            reject("cache_changed_before_ready");
            return m_status;
        }
        Bindings bindings;
        GpuPaintPersistentHierarchyGpuHeader observed;
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, m_header_ssbo);
        ::Slic3r::GUI::paint_compute::GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(observed), &observed);
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR || std::memcmp(&observed, &m_expected_header, sizeof(observed)) != 0) {
            reject("metadata_header_mismatch"); return m_status;
        }
        GpuPaintPersistentHierarchyRuntimeReport report;
        const auto base_status = gpu_paint_persistent_hierarchy_poll_candidate(m_base, report);
        if (base_status == RuntimeStatus::Pending) return Status::Pending;
        if (base_status != RuntimeStatus::Success ||
            gpu_paint_persistent_hierarchy_promote_candidate(
                m_base, 1u, m_revision.commit_revision, m_base_logical_hash, report) != RuntimeStatus::Success) {
            reject("implicit_base_publication"); return m_status;
        }
        ::Slic3r::GUI::paint_compute::DeleteSync(m_metadata_fence); m_metadata_fence = nullptr;
        m_status = Status::Ready;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_paged_store_residency result=ready"
                << " stroke_id=" << m_revision.stroke_id
                << " commit_revision=" << m_revision.commit_revision
                << " visible_hash=" << m_identity.visible_hash
                << " structure_hash=" << m_identity.structure_hash
                << " explicit_node_count=" << m_identity.explicit_node_count
                << " page_semantic_visible_hash="
                << m_semantic_identity.visible_hash
                << " page_semantic_structure_hash="
                << m_semantic_identity.structure_hash
                << " page_semantic_logical_node_count="
                << m_semantic_identity.logical_node_count
                << " resident_bytes=" << resident_bytes()
                << " elapsed_us=" << PaintProfiling::timestamp_us() - m_started_us
                << " policy=canonical_paged_store_v1 full_image_upload=0"
                << " canonical_page_receipt="
                << (m_request.page_baseline.valid() ?
                    "page_authority_v2" : "store_projection_v1")
                << " page_baseline_without_cpu_store="
                << PaintProfiling::bool_flag(
                       m_request.page_baseline.valid())
                << " authority_eligible="
                << PaintProfiling::bool_flag(
                       m_page_receipt_owner != nullptr &&
                       m_page_receipt_owner->authority_eligible());
        });
        return m_status;
    } catch (...) {
        reject("poll_exception"); return m_status;
    }
}

GpuPaintPersistentHierarchyGlView GpuPaintPagedStoreResidency::base_view() const noexcept
{
    if (m_status != Status::Ready || !owner_thread_matches() ||
        !(m_request.page_baseline.valid() ?
            m_semantic_identity ==
                m_request.page_baseline.semantic_identity :
            (m_page_receipt_owner != nullptr &&
             m_page_receipt_owner->matches(
                 m_page_receipt_owner->revision(), m_identity,
                 m_request.root_count, m_request.default_state)))) return {};
    observe_canonical_store_shadow();
    auto result = gpu_paint_persistent_hierarchy_committed_view(m_base);
    // Borrowers retain the entire facade, including its renderer cache. Charge
    // those actual allocations once when admitting a private working window.
    result.owner_resident_bytes = resident_bytes();
    return result;
}

bool GpuPaintPagedStoreResidency::prepare_display_residency(bool allow_cold_growth) noexcept
{
    if (m_status != Status::Ready || !m_renderer_qualified || !owner_thread_matches() ||
        !m_cache || m_cache->failed || m_display_growth_attempted || m_cache.use_count() != 1)
        return false;
    if (!allow_cold_growth && m_cache->has_cold_page_backing()) {
        if (!m_cold_display_growth_deferred_logged) {
            m_cold_display_growth_deferred_logged = true;
            try {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_display_residency result=deferred"
                        << " reason=exact_compact_pending"
                        << " stroke_id=" << m_revision.stroke_id
                        << " commit_revision=" << m_revision.commit_revision
                        << " archive_blocks=" << m_cache->archive->blocks.size()
                        << " cache_blocks=" << m_cache->cached_block_capacity
                        << " cold_page_backing=1 page_payload_read=0"
                        << " growth_attempt_consumed=0 authority_mutated=0";
                });
            } catch (...) {}
        }
        return false;
    }
    m_display_growth_attempted = true; // No repeated allocation attempts on camera motion.
    const char* enabled = std::getenv("CREALITY_GPU_PAINT_DISPLAY_RESIDENCY");
    if (enabled && std::strcmp(enabled, "0") == 0) return false;
    bool grown = false;
    try {
        const uint64_t started = PaintProfiling::timestamp_us();
        const uint32_t before = m_cache->cached_block_capacity;
        const uint64_t blocks = m_cache->archive->blocks.size();
        if (blocks <= before) return false;
        const uint64_t owned = resident_bytes();
        const auto budget = gpu_paint_query_memory_budget(owned);
        const uint64_t block_bytes = uint64_t(kGpuPaintArchiveBlockWords) * 4u;
        const uint64_t metadata = m_cache->resident_bytes - uint64_t(before) * block_bytes;
        GLint64 max_ssbo = 0; GLint max_texels = 0;
        ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_ssbo);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
        const uint64_t driver_limit = std::min<uint64_t>(
            uint64_t(std::max<GLint64>(0, max_ssbo)), uint64_t(std::max(0, max_texels)) * 4u);
        const bool limits_valid = ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
        // Display residency is prepared only after the committed Page is ready
        // and no stroke is active. Keep a bounded reserve for the next stroke
        // and other rendering, but do not reserve half of a multi-gigabyte
        // budget: that turns a 1.6 GiB archive into a permanently thrashing
        // 1 GiB window. Charge the complete replacement while the old cache
        // still lives. Unknown VRAM telemetry never justifies growth.
        const uint64_t headroom = budget.budget_bytes > owned ? budget.budget_bytes - owned : 0u;
        constexpr uint64_t display_reserve_floor = 256ull << 20u;
        constexpr uint64_t display_reserve_cap = 768ull << 20u;
        const uint64_t reserve = std::max<uint64_t>(display_reserve_floor,
            std::min<uint64_t>(display_reserve_cap, headroom / 2u));
        const uint64_t available = headroom > reserve ? headroom - reserve : 0u;
        const uint64_t limit = std::min<uint64_t>(driver_limit,
            std::min<uint64_t>(available, (1ull << 30u) + metadata));
        const uint32_t desired = static_cast<uint32_t>(std::min<uint64_t>(blocks,
            limit > metadata ? (limit - metadata) / block_bytes : 0u));
        const bool telemetry_admitted = limits_valid && budget.selected &&
            budget.telemetry.source != GpuPaintMemorySource::Unavailable &&
            budget.telemetry.gpu_available_valid;
        const bool admitted = telemetry_admitted && desired > before;
        const uint64_t old_cache_bytes = m_cache->resident_bytes;
        const uint64_t copied_bytes = old_cache_bytes;
        // Creating extra segments dispatches the root-index compute program.
        // Restore the render program and indexed SSBO bindings on every exit.
        Bindings bindings;
        bool segmented = false;
        uint32_t segment_capacity = before;
        if (telemetry_admitted && desired > before) {
            // The primary cache remains the bounded working window. Display
            // segments may use the larger budgeted capacity; using `before`
            // for every segment duplicates archive metadata so heavily that
            // segmentation itself is rejected on large multi-stroke archives.
            segment_capacity = desired;
            for (uint32_t attempt = 0u; attempt != 3u && !segmented; ++attempt) {
                segmented = m_cache->build_display_segments(
                    segment_capacity, available,
                    m_incremental_source_cache.get());
                if (segmented || segment_capacity >= blocks) break;
                const uint32_t doubled = segment_capacity >
                    std::numeric_limits<uint32_t>::max() / 2u ?
                    std::numeric_limits<uint32_t>::max() : segment_capacity * 2u;
                segment_capacity = static_cast<uint32_t>(std::min<uint64_t>(
                    blocks, std::max<uint64_t>(uint64_t(segment_capacity) + 1u, doubled)));
            }
        }
        grown = segmented || (admitted && desired > before &&
            m_cache->grow_display(desired, available));
        // Keep the predecessor alive until each display range has actually
        // been submitted once. The cache performs the page copy lazily from
        // that owner, then view() releases the temporary reference at the
        // next frame boundary.
        const uint64_t added_cache_bytes = segmented &&
            m_cache->resident_bytes >= old_cache_bytes ?
            m_cache->resident_bytes - old_cache_bytes : 0u;
        const char* reason = segmented ? "segmented" : grown ? "admitted" : !limits_valid ? "driver_query" :
            !budget.telemetry.gpu_available_valid || budget.telemetry.source == GpuPaintMemorySource::Unavailable ?
            "unknown_device_headroom" : desired <= before ? "budget_or_buffer_limit" : "allocation_or_pins";
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_display_residency result=" <<
                (segmented ? "segmented" : grown ? "grown" : "bounded")
                << " reason=" << reason
                << " stroke_id=" << m_revision.stroke_id << " commit_revision=" << m_revision.commit_revision
                << " old_cache_blocks=" << before << " desired_cache_blocks=" << desired
                << " cache_blocks=" << m_cache->cached_block_capacity << " archive_blocks=" << blocks
                << " driver_limit_bytes=" << driver_limit << " budget_bytes=" << budget.budget_bytes
                << " owned_before_bytes=" << owned << " replacement_budget_bytes=" << available
                << " reserve_bytes=" << reserve << " resident_bytes=" << resident_bytes()
                << " reserve_policy=bounded_display_reserve_v2"
                << " peak_admitted_bytes=" << gpu_paint_memory_add(owned,
                    segmented ? added_cache_bytes : grown ? m_cache->resident_bytes : 0u)
                << " gpu_copy_bytes=" << (grown && !segmented ? copied_bytes : 0u)
                << " prepare_display_us=" << PaintProfiling::timestamp_us() - started
                << " device_telemetry=" << PaintProfiling::bool_flag(budget.telemetry.gpu_available_valid)
                << " allocation_admitted=" << PaintProfiling::bool_flag(admitted || segmented)
                << " cache_segments=" << m_cache->display_segment_count()
                << " segment_capacity_hint=" << segment_capacity
                << " segmented_full_resident=" << PaintProfiling::bool_flag(
                    m_cache->display_is_segmented())
                << " full_resident_capacity=" << PaintProfiling::bool_flag(
                    m_cache->cached_block_capacity == blocks ||
                    m_cache->display_is_segmented())
                << " page_payload_upload=" << (segmented ? 1 : 0)
                << " page_payload_upload_mode=" << (segmented ? "lazy_segment_seed" : "none")
                << " authority_mutated=0";
        });
        return grown;
    } catch (...) { return grown; } // A logging failure must still refresh already-replaced GL names.
}

bool GpuPaintPagedStoreResidency::retire_display_seed_predecessor(
    const GpuPaintPersistentHierarchyGlView& completed_view) noexcept
{
    if (!owner_thread_matches() || !m_renderer_qualified ||
        m_status != Status::Ready || !m_cache || !m_incremental_source_cache ||
        !completed_view.resident || !completed_view.publication_verified ||
        completed_view.cow_parent_page_cache != m_cache.get())
        return false;
    const auto current = view();
    if (!current.resident || !current.publication_verified ||
        current.publication_serial != completed_view.publication_serial ||
        current.working_revision != completed_view.working_revision ||
        current.logical_hash != completed_view.logical_hash ||
        !m_incremental_source_cache || !m_cache->retire_display_seed_source())
        return false;
    const uint64_t predecessor_bytes = m_incremental_source_cache->resident_bytes;
    // The cache's raw seed must be revoked before releasing its shared owner.
    // Current Page authority/cache and independent working leases stay intact.
    m_incremental_source_cache.reset();
    try {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_display_seed result=retired"
                << " publication_serial=" << completed_view.publication_serial
                << " working_revision=" << completed_view.working_revision
                << " predecessor_bytes=" << predecessor_bytes
                << " current_cache_bytes=" << m_cache->resident_bytes
                << " page_fallback=exact_archive authority_mutated=0";
        });
    } catch (...) {}
    return true;
}

bool GpuPaintPagedStoreResidency::rebind_cold_page_baseline(
    const GpuPaintCanonicalPageBaseline& baseline) noexcept
{
    if (!owner_thread_matches() || !m_renderer_qualified || m_status != Status::Ready ||
        !m_cache || m_cache->failed || !baseline.valid())
        return false;
    const auto original = page_baseline();
    const auto current = m_canonical_store_shadow_owner ?
        m_canonical_store_shadow_owner->current_page_baseline() : GpuPaintCanonicalPageBaseline {};
    if (!original.valid() || !current.valid() ||
        original.revision != baseline.revision || original.semantic_identity != baseline.semantic_identity ||
        original.root_count != baseline.root_count || original.default_state != baseline.default_state ||
        original.canonical_source != baseline.canonical_source ||
        original.page_authority != baseline.page_authority ||
        original.cpu_store_fallback_available != baseline.cpu_store_fallback_available ||
        original.compatibility_identity_available != baseline.compatibility_identity_available ||
        (original.compatibility_identity_available && original.compatibility_identity != baseline.compatibility_identity) ||
        current.revision != baseline.revision || current.receipt != baseline.receipt ||
        current.archive != baseline.archive || current.semantic_identity != baseline.semantic_identity ||
        m_request.archive != original.archive || m_cache->archive != original.archive)
        return false;
    if (baseline.archive == original.archive)
        return baseline.receipt == original.receipt;
    if (!original.receipt || !baseline.receipt ||
        baseline.archive->cold_origin.lock() != original.archive ||
        baseline.receipt->page_semantic_tree() != original.receipt->page_semantic_tree() ||
        !m_cache->rebind_cold_archive(baseline.archive))
        return false;
    // All fallible checks have completed. Preserve headers, GL names, slots,
    // physical addresses and already-submitted commands for this same value.
    m_request.archive = baseline.archive;
    m_request.page_baseline = baseline;
    m_page_receipt_owner = baseline.receipt;
    m_cache->retire_display_seed_source();
    m_incremental_source_cache.reset();
    m_request.reusable_page_cache.reset();
    try {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_paged_store_residency result=cold_rebound"
                << " commit_revision=" << m_revision.commit_revision
                << " semantic_visible_hash=" << m_semantic_identity.visible_hash
                << " upload_bytes=0 gl_names_preserved=1 physical_addresses_preserved=1"
                << " old_frame_proof_relabelled=0";
        });
    } catch (...) {}
    return true;
}

GpuPaintPersistentHierarchyGlView GpuPaintPagedStoreResidency::view() const noexcept
{
    if (!m_renderer_qualified) return {};
    if (m_incremental_source_cache != nullptr && m_cache != nullptr &&
        m_cache->display_reuse_complete() &&
        m_cache->retire_display_seed_source())
        m_incremental_source_cache.reset();
    auto result = base_view();
    if (!result.resident || !m_cache || m_cache->failed) return {};
    result.header_ssbo = m_header_ssbo;
    result.cow_override = true;
    result.cow_override_ssbo = m_local_ssbo;
    result.cow_override_tbo = m_local_tbo;
    result.cow_root_override_capacity = kEmptyLocalRoots;
    result.cow_root_override_count = 0u;
    result.cow_base_page_capacity = kSourcePages + m_parent_pages;
    result.cow_override_page_capacity = kEmptyLocalPages;
    result.cow_override_page_count = 0u;
    result.cow_parent_page_cache = m_cache.get();
    result.cow_parent_override_ssbo = m_cache->buffer;
    result.cow_parent_override_tbo = m_cache->texture;
    result.cow_parent_root_override_capacity = m_cache->root_capacity;
    result.cow_parent_root_override_count = static_cast<uint32_t>(m_cache->archive->roots.size());
    result.cow_parent_base_page_capacity = kSourcePages;
    result.cow_parent_override_page_capacity = m_parent_pages;
    result.cow_parent_override_page_count = m_parent_pages;
    result.page_capacity = m_expected_header.page_capacity;
    result.logical_hash = m_request.page_baseline.valid() ?
        m_semantic_identity.visible_hash : m_identity.visible_hash;
    result.wire_hash = m_base_wire_hash;
    result.resident_bytes = result.owner_resident_bytes = resident_bytes();
    return result;
}

bool GpuPaintPagedStoreResidency::matches(const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity) const noexcept
{
    return m_renderer_qualified && (m_status == Status::Pending || m_status == Status::Ready) &&
        m_revision == revision &&
        (!m_request.page_baseline.valid() ||
         m_request.page_baseline.compatibility_identity_available) &&
        m_identity == identity;
}

bool GpuPaintPagedStoreResidency::matches(
    const SurfacePaintRevision& revision,
    const GpuPaintPageSemanticIdentityV2& identity) const noexcept
{
    return m_renderer_qualified &&
        (m_status == Status::Pending || m_status == Status::Ready) &&
        m_revision == revision && identity.valid() &&
        m_semantic_identity == identity;
}

const SurfacePaintSparseStructuralSnapshotReceipt* GpuPaintPagedStoreResidency::receipt() const noexcept
{
    if (!m_renderer_qualified || (m_status != Status::Pending && m_status != Status::Ready)) return nullptr;
    if (m_request.page_baseline.valid()) {
        // A terminal candidate carries its predecessor Store receipt as
        // evidence. Never expose that receipt as the current Page value.
        if (!m_request.page_baseline.cpu_store_fallback_available ||
            m_page_receipt_owner == nullptr)
            return nullptr;
        return &m_page_receipt_owner->store_receipt();
    }
    if (m_request.receipt.valid() && m_request.receipt.identity() == m_identity &&
        m_request.receipt.snapshot().default_state == m_request.default_state)
        return &m_request.receipt;
    if (source_matches(m_request)) return &m_request.archive->canonical_source->receipt();
    return nullptr;
}

uint64_t GpuPaintPagedStoreResidency::resident_bytes() const noexcept
{
    uint64_t bytes = m_base.committed.resident_bytes;
    if (!add_bytes(m_base.candidate.resident_bytes, bytes) ||
        !add_bytes(m_header_ssbo != 0u ? m_local_bytes : 0u, bytes) ||
        !add_bytes(m_cache != nullptr ? m_cache->resident_bytes : 0u, bytes) ||
        !add_bytes(m_incremental_source_cache != nullptr ?
            m_incremental_source_cache->resident_bytes : 0u, bytes)) return UINT64_MAX;
    return bytes;
}

void GpuPaintPagedStoreResidency::reject(const char* reason) noexcept
{
    const auto revision = m_revision;
    const uint64_t peak = m_peak_bytes, budget = m_budget_bytes;
    (void)release();
    m_status = Status::Rejected;
    try {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_paged_store_residency result=rejected"
                << " stroke_id=" << revision.stroke_id << " commit_revision=" << revision.commit_revision
                << " reason=" << reason << " peak_resident_bytes=" << peak
                << " budget_bytes=" << budget << " authority_unchanged=1";
        });
    } catch (...) {}
}

void GpuPaintPagedStoreResidency::collect_memory(GpuPaintMemoryInventory& inventory) const noexcept
{
    inventory.image("paged.base.committed", m_base.committed);
    inventory.image("paged.base.candidate", m_base.candidate);
    inventory.buffer("paged.header", m_header_ssbo);
    inventory.buffer("paged.local", m_local_ssbo);
    if (m_cache) {
        m_cache->collect_display_memory(inventory);
        inventory.host("paged.upload_staging", m_cache->upload_staging_bytes());
    }
    // An incremental successor temporarily keeps its predecessor alive while
    // display segments copy unchanged payloads. Inventory both owners so a
    // boundary snapshot cannot mistake that deliberate transition peak for a
    // leaked or untracked allocation.
    if (m_incremental_source_cache) {
        m_incremental_source_cache->collect_display_memory(inventory);
        inventory.host("paged.incremental_source_upload_staging",
            m_incremental_source_cache->upload_staging_bytes());
    }
}

void GpuPaintPagedStoreResidency::abandon_context() noexcept
{
    if (m_abandoned) return;
    m_abandoned = true;
    if (m_prepare_cancel) m_prepare_cancel->store(true, std::memory_order_relaxed);
    m_prepare_cancel.reset();
    m_prepare = {};
    // The old context is gone. Retire buffer accounting and forget all other
    // names; nested owners must follow the same no-GL abandonment path.
    if (m_local_ssbo) gpu_paint_track_buffer_retirement(m_local_ssbo);
    if (m_header_ssbo) gpu_paint_track_buffer_retirement(m_header_ssbo);
    m_metadata_fence = nullptr;
    m_local_tbo = m_local_ssbo = m_header_ssbo = 0u;
    if (m_cache) m_cache->abandon_context();
    if (m_incremental_source_cache) m_incremental_source_cache->abandon_context();
    m_cache.reset();
    m_incremental_source_cache.reset();
    gpu_paint_persistent_hierarchy_abandon_context(m_base);
    m_request = {};
    m_revision = {};
    m_identity = {};
    m_semantic_identity = {};
    m_page_receipt_owner.reset();
    m_canonical_store_shadow_owner.reset();
    m_canonical_store_shadow_observed_commit_revision = 0u;
    m_canonical_store_shadow_observed_logical_hash = 0u;
    m_expected_header = {};
    m_local_bytes = m_peak_bytes = m_budget_bytes = m_started_us = 0u;
    m_display_growth_attempted = false;
    m_cold_display_growth_deferred_logged = false;
    m_parent_pages = 0u;
    m_base_logical_hash = m_base_wire_hash = 0u;
    m_status = Status::Empty;
    m_renderer_qualified = false;
    m_owner_thread_bound = false;
    m_owner_thread = {};
}

bool GpuPaintPagedStoreResidency::cancel_preparation_and_poll() noexcept
{
    if (m_prepare_cancel) m_prepare_cancel->store(true, std::memory_order_relaxed);
    if (m_prepare_done && !m_prepare_done->load(std::memory_order_acquire)) return false;
    m_prepare = {};
    return true;
}

bool GpuPaintPagedStoreResidency::release() noexcept
{
    if (m_abandoned) return true;
    if (!owner_thread_matches()) return false;
    if (m_prepare_cancel) m_prepare_cancel->store(true, std::memory_order_relaxed);
    m_prepare_cancel.reset();
    m_prepare = {};
    if (m_metadata_fence) ::Slic3r::GUI::paint_compute::DeleteSync(m_metadata_fence);
    m_metadata_fence = nullptr;
    if (m_local_tbo) ::Slic3r::GUI::paint_compute::DeleteTextures(1, &m_local_tbo);
    gpu_paint_track_buffer_retirement(m_local_ssbo);
    gpu_paint_track_buffer_retirement(m_header_ssbo);
    if (m_local_ssbo) ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &m_local_ssbo);
    if (m_header_ssbo) ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &m_header_ssbo);
    m_local_tbo = m_local_ssbo = m_header_ssbo = 0u;
    m_cache.reset();
    m_incremental_source_cache.reset();
    const bool released = gpu_paint_persistent_hierarchy_release(m_base);
    m_request = {};
    m_revision = {};
    m_identity = {};
    m_semantic_identity = {};
    m_page_receipt_owner.reset();
    m_canonical_store_shadow_owner.reset();
    m_canonical_store_shadow_observed_commit_revision = 0u;
    m_canonical_store_shadow_observed_logical_hash = 0u;
    m_expected_header = {};
    m_local_bytes = m_peak_bytes = m_budget_bytes = m_started_us = 0u;
    m_display_growth_attempted = false;
    m_cold_display_growth_deferred_logged = false;
    m_parent_pages = 0u;
    m_base_logical_hash = m_base_wire_hash = 0u;
    m_status = Status::Empty;
    m_renderer_qualified = false;
    m_owner_thread_bound = false;
    m_owner_thread = {};
    return released;
}

} // namespace Slic3r::GUI
