// Included once at the end of MeshResources.cpp, outside its namespace.
#include "CompactDisplayTransfer.hpp"
#include "PagedStoreResidency.hpp"
#include "PageDisplayLeaseState.hpp"
#include <utility>

namespace Slic3r::GUI {

namespace {

void release_indexed_source_transfer(GpuPaintCompactDisplayTransfer& transfer) noexcept
{
    if (transfer.source_position_texture)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &transfer.source_position_texture);
    if (transfer.source_position_buffer)
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &transfer.source_position_buffer);
    if (transfer.source_facet_index_texture)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &transfer.source_facet_index_texture);
    if (transfer.source_facet_index_buffer)
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &transfer.source_facet_index_buffer);
    if (transfer.source_facet_normal_texture)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &transfer.source_facet_normal_texture);
    if (transfer.source_facet_normal_buffer)
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &transfer.source_facet_normal_buffer);
    transfer.source_position_texture = transfer.source_position_buffer = 0u;
    transfer.source_facet_index_texture = transfer.source_facet_index_buffer = 0u;
    transfer.source_facet_normal_texture = transfer.source_facet_normal_buffer = 0u;
    transfer.source_position_bytes = transfer.source_facet_index_bytes =
        transfer.source_facet_normal_bytes = transfer.source_facet_count = 0u;
    transfer.source_mesh_idx = -1;
    transfer.source_mesh_revision = transfer.source_domain_revision = 0u;
    transfer.source_visibility.clear();
}

void abandon_indexed_source_transfer(GpuPaintCompactDisplayTransfer& transfer) noexcept
{
    for (GLuint buffer : {transfer.source_position_buffer,
            transfer.source_facet_index_buffer, transfer.source_facet_normal_buffer})
        if (buffer) gpu_paint_track_buffer_retirement(buffer);
    transfer.source_position_texture = transfer.source_position_buffer = 0u;
    transfer.source_facet_index_texture = transfer.source_facet_index_buffer = 0u;
    transfer.source_facet_normal_texture = transfer.source_facet_normal_buffer = 0u;
    transfer.source_position_bytes = transfer.source_facet_index_bytes =
        transfer.source_facet_normal_bytes = transfer.source_facet_count = 0u;
    transfer.source_mesh_idx = -1;
    transfer.source_mesh_revision = transfer.source_domain_revision = 0u;
    transfer.source_visibility.clear();
}

} // namespace

void gpu_paint_release_compact_display_transfer(GpuPaintCompactDisplayTransfer& transfer) noexcept
{
    release_compact_history_entry(transfer.display);
    release_indexed_source_transfer(transfer);
    transfer.page_residency.reset();
}

void gpu_paint_abandon_compact_display_transfer(GpuPaintCompactDisplayTransfer& transfer) noexcept
{
    const auto& entry = transfer.display;
    for (GLuint buffer : {entry.root_display_buffer, entry.mixed_root_buffer,
            entry.mixed_group_buffer, entry.mixed_tail_buffer})
        if (buffer) gpu_paint_track_buffer_retirement(buffer);
    transfer.display = {};
    abandon_indexed_source_transfer(transfer);
    if (transfer.page_residency)
        transfer.page_residency->abandon_context();
    transfer.page_residency.reset();
}

GpuPaintCompactDisplayTransfer::~GpuPaintCompactDisplayTransfer()
{
    gpu_paint_release_compact_display_transfer(*this);
}

GpuPaintCompactDisplayTransfer::GpuPaintCompactDisplayTransfer(
    GpuPaintCompactDisplayTransfer&& other) noexcept :
    display(std::move(other.display)),
    page_residency(std::move(other.page_residency)),
    source_position_buffer(std::exchange(other.source_position_buffer, 0u)),
    source_position_texture(std::exchange(other.source_position_texture, 0u)),
    source_facet_index_buffer(std::exchange(other.source_facet_index_buffer, 0u)),
    source_facet_index_texture(std::exchange(other.source_facet_index_texture, 0u)),
    source_facet_normal_buffer(std::exchange(other.source_facet_normal_buffer, 0u)),
    source_facet_normal_texture(std::exchange(other.source_facet_normal_texture, 0u)),
    source_position_bytes(std::exchange(other.source_position_bytes, 0u)),
    source_facet_index_bytes(std::exchange(other.source_facet_index_bytes, 0u)),
    source_facet_normal_bytes(std::exchange(other.source_facet_normal_bytes, 0u)),
    source_facet_count(std::exchange(other.source_facet_count, 0u)),
    source_mesh_idx(std::exchange(other.source_mesh_idx, -1)),
    source_mesh_revision(std::exchange(other.source_mesh_revision, 0u)),
    source_domain_revision(std::exchange(other.source_domain_revision, 0u)),
    source_visibility(std::move(other.source_visibility))
{
    other.display = {};
}

GpuPaintCompactDisplayTransfer& GpuPaintCompactDisplayTransfer::operator=(
    GpuPaintCompactDisplayTransfer&& other) noexcept
{
    if (this != &other) {
        gpu_paint_release_compact_display_transfer(*this);
        display = std::move(other.display);
        page_residency = std::move(other.page_residency);
        source_position_buffer = std::exchange(other.source_position_buffer, 0u);
        source_position_texture = std::exchange(other.source_position_texture, 0u);
        source_facet_index_buffer = std::exchange(other.source_facet_index_buffer, 0u);
        source_facet_index_texture = std::exchange(other.source_facet_index_texture, 0u);
        source_facet_normal_buffer = std::exchange(other.source_facet_normal_buffer, 0u);
        source_facet_normal_texture = std::exchange(other.source_facet_normal_texture, 0u);
        source_position_bytes = std::exchange(other.source_position_bytes, 0u);
        source_facet_index_bytes = std::exchange(other.source_facet_index_bytes, 0u);
        source_facet_normal_bytes = std::exchange(other.source_facet_normal_bytes, 0u);
        source_facet_count = std::exchange(other.source_facet_count, 0u);
        source_mesh_idx = std::exchange(other.source_mesh_idx, -1);
        source_mesh_revision = std::exchange(other.source_mesh_revision, 0u);
        source_domain_revision = std::exchange(other.source_domain_revision, 0u);
        source_visibility = std::move(other.source_visibility);
        other.display = {};
    }
    return *this;
}

static bool compact_projection_transfer_ready(const GpuPaintMeshResources& src,
    const GpuPaintCanonicalPageBaseline& value) noexcept
{
    const auto candidate = src.root_display_projection;
    if (!value.valid() || !value.semantic_identity.valid() ||
        value.default_state != SurfacePaintState::Unpainted ||
        value.root_count != src.source_facet_count ||
        value.revision.mesh_revision != src.mesh_revision ||
        value.revision.domain_revision != src.domain_revision ||
        !candidate || !candidate->ready.load(std::memory_order_acquire) ||
        candidate->failed.load(std::memory_order_acquire) ||
        candidate->cancelled.load(std::memory_order_relaxed) ||
        !candidate->archive || !candidate->archive->page_semantic_tree ||
        candidate->archive != value.archive ||
        candidate->archive->page_semantic_tree->identity != value.semantic_identity ||
        candidate->working_revision != value.revision.commit_revision ||
        !candidate->compact_build_complete || candidate->compact_build_failed ||
        !candidate->coverage.valid() ||
        !src.paged_store_residency ||
        !compact_value_draw_coverage_complete(src, *value.archive,
            src.paged_store_residency->view(), candidate->mixed_roots) ||
        !src.compact_mixed_ready || !src.root_display_buffer || !src.root_display_texture ||
        !src.source_position_buffer || !src.source_position_tbo_texture ||
        !src.source_facet_index_buffer || !src.source_facet_index_tbo_texture ||
        !src.source_facet_normal_ssbo || !src.source_facet_normal_tbo_texture ||
        !src.indexed_source_visibility.valid() ||
        !src.paged_store_residency ||
        src.paged_store_residency->status() != GpuPaintPagedStoreResidencyStatus::Ready ||
        !src.paged_store_residency->view().resident ||
        !src.paged_store_residency->view().publication_verified ||
        src.paged_store_residency->page_baseline().revision != value.revision ||
        src.paged_store_residency->page_baseline().semantic_identity != value.semantic_identity ||
        src.paged_store_residency->page_baseline().archive != value.archive ||
        src.root_display_uploaded_bytes != value.root_count ||
        src.root_display_publication_serial != candidate->publication_serial ||
        src.root_display_working_revision != candidate->working_revision ||
        src.root_display_logical_hash != candidate->logical_hash ||
        src.compact_mixed_publication_serial != candidate->publication_serial ||
        src.compact_mixed_working_revision != candidate->working_revision ||
        src.compact_mixed_logical_hash != candidate->logical_hash ||
        !candidate->labels.empty() || !candidate->compact_mixed_roots.empty() ||
        !candidate->compact_group_words.empty())
        return false;
    return true;
}

bool gpu_paint_compact_display_transfer_ready(const GpuPaintMeshResources& src,
    const GpuPaintCanonicalPageBaseline& value) noexcept
{
    if (!src.initialized || !src.enabled_for_mesh ||
        !value.valid() || !value.semantic_identity.valid() ||
        value.default_state != SurfacePaintState::Unpainted ||
        value.root_count != src.source_facet_count ||
        value.root_count > uint64_t(std::numeric_limits<GLsizei>::max()) / 3u ||
        src.index_count != GLsizei(uint64_t(value.root_count) * 3u) ||
        src.source_position_bytes == 0u ||
        src.source_facet_index_bytes != uint64_t(value.root_count) * 3u * sizeof(uint32_t) ||
        src.source_facet_normal_bytes != uint64_t(value.root_count) * 3u * sizeof(float) ||
        value.revision.mesh_revision != src.mesh_revision ||
        value.revision.domain_revision != src.domain_revision ||
        !src.source_position_buffer || !src.source_position_tbo_texture ||
        !src.source_facet_index_buffer || !src.source_facet_index_tbo_texture ||
        !src.source_facet_normal_ssbo || !src.source_facet_normal_tbo_texture ||
        !src.indexed_source_visibility.valid() ||
        src.indexed_source_visibility.source_facets != value.root_count ||
        !src.paged_store_residency ||
        src.paged_store_residency->status() != GpuPaintPagedStoreResidencyStatus::Ready ||
        !GpuPaintPageDisplayLeaseState::same_baseline(value,
            src.paged_store_residency->page_baseline()))
        return false;
    const auto view = src.paged_store_residency->view();
    if (!view.resident || !view.publication_verified || !view.cow_parent_page_cache ||
        view.cow_parent_page_cache->archive != value.archive ||
        view.working_revision != value.revision.commit_revision)
        return false;
    // The pre-existing complete compact route also supports verified Store
    // shadows with a Page-semantic display. Only the new Page-only route needs
    // a current active Page authority; neither route may borrow the other's proof.
    if (compact_projection_transfer_ready(src, value))
        return true;
    if (!value.page_authority)
        return false;
    const auto owner = src.paged_store_residency->canonical_store_owner();
    if (!owner || !owner->page_authority_active() || owner->page_authority_circuit_broken() ||
        !GpuPaintPageDisplayLeaseState::same_baseline(value, owner->current_page_baseline()))
        return false;
    for (GLuint buffer : {src.source_position_buffer, src.source_facet_index_buffer,
            src.source_facet_normal_ssbo})
        if (::glIsBuffer(buffer) != GL_TRUE) return false;
    for (GLuint texture : {src.source_position_tbo_texture, src.source_facet_index_tbo_texture,
            src.source_facet_normal_tbo_texture})
        if (::glIsTexture(texture) != GL_TRUE) return false;
    return true;
}

bool gpu_paint_take_compact_display(GpuPaintMeshResources& src,
    const GpuPaintCanonicalPageBaseline& value,
    GpuPaintCompactDisplayTransfer& target) noexcept
{
    if (target.valid() || target.source_valid() || target.page_residency ||
        !gpu_paint_compact_display_transfer_ready(src, value))
        return false;
    // The source/Page tuple is mandatory; only a complete independently
    // verified compact derivative may accompany it. Incomplete work stays in
    // the painter for normal cancellation/release and cannot certify coverage.
    const auto candidate = compact_projection_transfer_ready(src, value) ?
        src.root_display_projection : nullptr;

    auto& entry = target.display;
    entry.key.revision = value.revision;
    entry.key.identity = value.semantic_identity;
    entry.key.root_count = value.root_count;
    entry.key.default_state = value.default_state;
    entry.key.mesh_idx = src.mesh_idx;
    entry.key.valid = true;
    entry.projection = candidate;
    if (candidate) {
        entry.root_display_buffer = std::exchange(src.root_display_buffer, 0u);
        entry.root_display_texture = std::exchange(src.root_display_texture, 0u);
        entry.mixed_root_buffer = std::exchange(src.compact_mixed_root_buffer, 0u);
        entry.mixed_root_texture = std::exchange(src.compact_mixed_root_texture, 0u);
        entry.mixed_group_buffer = std::exchange(src.compact_mixed_group_buffer, 0u);
        entry.mixed_group_texture = std::exchange(src.compact_mixed_group_texture, 0u);
        entry.mixed_tail_buffer = std::exchange(src.compact_mixed_group_tail_buffer, 0u);
        entry.mixed_tail_texture = std::exchange(src.compact_mixed_group_tail_texture, 0u);
        entry.root_display_bytes = std::exchange(src.root_display_uploaded_bytes, 0u);
        entry.mixed_root_bytes = std::exchange(src.compact_mixed_roots_uploaded_bytes, 0u);
        entry.mixed_group_bytes = std::exchange(src.compact_mixed_uploaded_bytes, 0u);
        entry.mixed_group_split_bytes = std::exchange(src.compact_mixed_group_split_bytes, 0u);
    }
    target.source_position_buffer = std::exchange(src.source_position_buffer, 0u);
    target.source_position_texture = std::exchange(src.source_position_tbo_texture, 0u);
    target.source_facet_index_buffer = std::exchange(src.source_facet_index_buffer, 0u);
    target.source_facet_index_texture = std::exchange(src.source_facet_index_tbo_texture, 0u);
    target.source_facet_normal_buffer = std::exchange(src.source_facet_normal_ssbo, 0u);
    target.source_facet_normal_texture = std::exchange(src.source_facet_normal_tbo_texture, 0u);
    target.source_position_bytes = std::exchange(src.source_position_bytes, 0u);
    target.source_facet_index_bytes = std::exchange(src.source_facet_index_bytes, 0u);
    target.source_facet_normal_bytes = std::exchange(src.source_facet_normal_bytes, 0u);
    target.source_facet_count = src.source_facet_count;
    target.source_mesh_idx = src.mesh_idx;
    target.source_mesh_revision = src.mesh_revision;
    target.source_domain_revision = src.domain_revision;
    target.source_visibility = std::move(src.indexed_source_visibility);
    target.page_residency = src.paged_store_residency;
    // No compact worker remains after ready. A Page-only transfer keeps no
    // optional derivative and leaves that producer in the old owner's cleanup.
    if (candidate) {
        candidate->archive.reset();
        std::vector<std::array<uint32_t, 2>>().swap(candidate->mixed_ranges);
        candidate->mixed_ranges_complete = false;
        entry.retained_bytes = gpu_paint_memory_add(
            gpu_paint_memory_add(entry.root_display_bytes, entry.mixed_root_bytes),
            gpu_paint_memory_add(entry.mixed_group_bytes,
                sizeof(entry) + compact_projection_host_bytes(*candidate)));
        src.root_display_projection.reset();
        src.root_display_publication_serial = src.root_display_working_revision =
            src.root_display_logical_hash = 0u;
        src.compact_mixed_publication_serial = src.compact_mixed_working_revision =
            src.compact_mixed_logical_hash = 0u;
        src.compact_mixed_ready = false;
        src.compact_display_value_key = {};
    } else {
        entry.retained_bytes = sizeof(entry);
    }
    src.hover_frame_cache_valid = false;
    src.clear_color_certificate();
    src.hover_frame_cache_archive_complete = false;
    src.hover_frame_cache_adoption_receipt = {};
    src.pending_color_cache.valid = false;
    return true;
}

bool gpu_paint_adopt_indexed_source(GpuPaintMeshResources& dst,
    GpuPaintCompactDisplayTransfer& source) noexcept
{
    if (!source.source_valid() || dst.initialized)
        return false;
    const auto& source_visibility = source.source_visibility;
    if (source.source_facet_count > size_t(std::numeric_limits<GLsizei>::max()) / 3u ||
        source_visibility.source_facets != source.source_facet_count)
        return false;
    dst.mesh_idx = source.source_mesh_idx;
    dst.mesh_revision = source.source_mesh_revision;
    dst.domain_revision = source.source_domain_revision;
    dst.source_facet_count = source.source_facet_count;
    dst.index_count = GLsizei(source.source_facet_count * 3u);
    dst.domain_mode = GpuPaintDomainMode::SourceFacetImplicit;
    dst.domain_cell_count = source.source_facet_count;
    dst.lightweight_overlay = true;
    dst.page_native_resources = false;
    dst.full_state_upload_required = false;
    dst.has_mixed_source_facets = true;
    dst.canonical_frame_cache_scope_isolated = false;
    dst.source_position_buffer = std::exchange(source.source_position_buffer, 0u);
    dst.source_position_tbo_texture = std::exchange(source.source_position_texture, 0u);
    dst.source_facet_index_buffer = std::exchange(source.source_facet_index_buffer, 0u);
    dst.source_facet_index_tbo_texture = std::exchange(source.source_facet_index_texture, 0u);
    dst.source_facet_normal_ssbo = std::exchange(source.source_facet_normal_buffer, 0u);
    dst.source_facet_normal_tbo_texture = std::exchange(source.source_facet_normal_texture, 0u);
    dst.source_position_bytes = std::exchange(source.source_position_bytes, 0u);
    dst.source_facet_index_bytes = std::exchange(source.source_facet_index_bytes, 0u);
    dst.source_facet_normal_bytes = std::exchange(source.source_facet_normal_bytes, 0u);
    dst.indexed_source_visibility = std::move(source.source_visibility);
    dst.initialized = true;
    dst.enabled_for_mesh = true;
    source.source_facet_count = 0u;
    source.source_mesh_idx = -1;
    source.source_mesh_revision = source.source_domain_revision = 0u;
    return true;
}

bool gpu_paint_adopt_paged_residency(GpuPaintMeshResources& dst,
    GpuPaintCompactDisplayTransfer& source) noexcept
{
    if (!source.page_residency || dst.paged_store_residency ||
        source.page_residency->status() != GpuPaintPagedStoreResidencyStatus::Ready)
        return false;
    const auto value = source.page_residency->page_baseline();
    if (!value.valid() || !source.display.key.valid ||
        value.revision != source.display.key.revision ||
        value.semantic_identity != source.display.key.identity ||
        value.root_count != source.display.key.root_count ||
        value.default_state != source.display.key.default_state ||
        !source.page_residency->view().resident ||
        !source.page_residency->view().publication_verified)
        return false;
    dst.paged_store_residency = std::move(source.page_residency);
    return true;
}

bool gpu_paint_adopt_compact_display(GpuPaintMeshResources& dst,
    GpuPaintCompactDisplayTransfer& source) noexcept
{
    if (!source.has_compact_display() || !dst.paged_store_residency ||
        dst.paged_store_residency->status() != GpuPaintPagedStoreResidencyStatus::Ready)
        return false;
    const auto value = dst.paged_store_residency->page_baseline();
    const auto view = dst.paged_store_residency->view();
    const auto& key = source.display.key;
    const auto& candidate = source.display.projection;
    if (!value.valid() || !key.valid || !view.resident || !view.publication_verified ||
        !candidate->ready.load(std::memory_order_acquire) ||
        candidate->failed.load(std::memory_order_acquire) ||
        candidate->cancelled.load(std::memory_order_relaxed) ||
        !candidate->compact_build_complete || candidate->compact_build_failed ||
        candidate->working_revision != key.revision.commit_revision ||
        candidate->uniform_roots != candidate->coverage.uniform_roots ||
        candidate->mixed_roots != candidate->coverage.mixed_roots ||
        candidate->compact_build_actual_groups != candidate->coverage.groups ||
        candidate->compact_build_actual_mixed_roots != candidate->coverage.mixed_roots ||
        !candidate->labels.empty() || !candidate->compact_mixed_roots.empty() ||
        !candidate->compact_group_words.empty() ||
        value.revision != key.revision || value.semantic_identity != key.identity ||
        value.root_count != key.root_count || value.default_state != key.default_state ||
        dst.mesh_idx != key.mesh_idx || dst.mesh_revision != key.revision.mesh_revision ||
        dst.domain_revision != key.revision.domain_revision || dst.source_facet_count != key.root_count ||
        !view.cow_parent_page_cache || view.cow_parent_page_cache->archive != value.archive ||
        !value.archive->page_semantic_tree ||
        value.archive->page_semantic_tree->identity != key.identity ||
        !candidate->coverage.covers_draw(value.semantic_identity,
            value.root_count, candidate->mixed_roots,
            source.display.root_display_bytes, source.display.mixed_root_bytes,
            source.display.mixed_group_bytes) ||
        view.working_revision != value.revision.commit_revision)
        return false;
    auto& entry = source.display;
    if (!entry.root_display_buffer || !entry.root_display_texture ||
        (entry.projection->coverage.mixed_roots != 0u &&
            (!entry.mixed_root_buffer || !entry.mixed_root_texture ||
             !entry.mixed_group_buffer || !entry.mixed_group_texture)) ||
        entry.mixed_group_split_bytes > entry.mixed_group_bytes ||
        entry.mixed_group_split_bytes % 16u != 0u ||
        (entry.mixed_group_split_bytes != entry.mixed_group_bytes &&
            (!entry.mixed_tail_buffer || !entry.mixed_tail_texture)))
        return false;
    const std::array<GLuint, 4> buffers{entry.root_display_buffer, entry.mixed_root_buffer,
        entry.mixed_group_buffer, entry.mixed_tail_buffer};
    const std::array<GLuint, 4> textures{entry.root_display_texture, entry.mixed_root_texture,
        entry.mixed_group_texture, entry.mixed_tail_texture};
    for (GLuint buffer : buffers) if (buffer && ::glIsBuffer(buffer) != GL_TRUE) return false;
    for (GLuint texture : textures) if (texture && ::glIsTexture(texture) != GL_TRUE) return false;
    if (dst.root_display_projection)
        dst.root_display_projection->cancelled.store(true, std::memory_order_relaxed);
    dst.root_display_projection.reset();
    release_root_display_upload(dst);
    release_compact_mixed_projection(dst);
    trim_compact_display_history(dst, 0u, false);
    dst.root_display_projection = entry.projection;
    entry.projection->archive = value.archive;
    entry.projection->publication_serial = view.publication_serial;
    entry.projection->working_revision = view.working_revision;
    entry.projection->logical_hash = view.logical_hash;
    dst.root_display_buffer = entry.root_display_buffer;
    dst.root_display_texture = entry.root_display_texture;
    dst.root_display_uploaded_bytes = entry.root_display_bytes;
    dst.root_display_publication_serial = view.publication_serial;
    dst.root_display_working_revision = view.working_revision;
    dst.root_display_logical_hash = view.logical_hash;
    dst.compact_mixed_root_buffer = entry.mixed_root_buffer;
    dst.compact_mixed_root_texture = entry.mixed_root_texture;
    dst.compact_mixed_group_buffer = entry.mixed_group_buffer;
    dst.compact_mixed_group_texture = entry.mixed_group_texture;
    dst.compact_mixed_group_tail_buffer = entry.mixed_tail_buffer;
    dst.compact_mixed_group_tail_texture = entry.mixed_tail_texture;
    dst.compact_mixed_roots_uploaded_bytes = entry.mixed_root_bytes;
    dst.compact_mixed_uploaded_bytes = entry.mixed_group_bytes;
    dst.compact_mixed_group_split_bytes = entry.mixed_group_split_bytes;
    dst.compact_mixed_publication_serial = view.publication_serial;
    dst.compact_mixed_working_revision = view.working_revision;
    dst.compact_mixed_logical_hash = view.logical_hash;
    dst.compact_mixed_ready = true;
    dst.compact_display_value_key = compact_value_key(value, dst.mesh_idx);
    dst.hover_frame_cache_valid = false;
    dst.clear_color_certificate();
    dst.hover_frame_cache_archive_complete = false;
    dst.hover_frame_cache_adoption_receipt = {};
    dst.pending_color_cache.valid = false;
    // Neither last_render state nor an adoption/ACK receipt is transferred.
    source.display = {};
    return true;
}

} // namespace Slic3r::GUI
