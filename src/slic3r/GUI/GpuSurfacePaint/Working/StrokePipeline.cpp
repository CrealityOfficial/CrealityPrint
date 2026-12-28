// Implements the transient compute-preview pipeline. C++ record layouts,
// counter slots, shader bindings, and dispatch barriers form one internal wire
// contract. The host owns commit/fallback policy; this file only produces
// preview state, diagnostics, and a validated dirty delta.
#include "../Compute/ComputeBackend.hpp"
#include "StrokePipeline.hpp"
#include "AcceptedHeightBuilderInput.hpp"

#include "DirtyAppend.hpp"
#include "../Rendering/MeshResources.hpp"
#include "../Diagnostics/MemoryDiagnostics.hpp"
#include "../Rendering/PagedStoreResidency.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintCoverage.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <vector>
#include <type_traits>

namespace Slic3r::GUI {

namespace {

struct GpuPaintChunkBBoxRecord {
    float bmin[4];
    float bmax[4];
};

struct GpuPaintChunkMetaRecord {
    uint32_t facet_offset = 0;
    uint32_t facet_count  = 0;
    uint32_t reserved0    = 0;
    uint32_t reserved1    = 0;
};

struct GpuPaintFacetNeighborRecord {
    int32_t neighbor[4] = { -1, -1, -1, -1 };
};

// Local aliases keep the existing call sites readable while deriving every byte
// offset from the shared C++ wire contract in GpuPaintDirtyAppend.hpp.
constexpr size_t CounterCandidateChunkCount = gpu_paint_counter_slot(GpuPaintCounterSlot::CandidateChunkCount);
constexpr size_t CounterCoveredDomainCellCount = gpu_paint_counter_slot(GpuPaintCounterSlot::CoveredDomainCellCount);
constexpr size_t CounterDirtyFacetCount = gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyFacetCount);
constexpr size_t CounterDirtyDomainCellCount = gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyDomainCellCount);
constexpr size_t CounterRegionVisitedFacetCount = gpu_paint_counter_slot(GpuPaintCounterSlot::RegionVisitedFacetCount);
constexpr size_t CounterRegionFrontierStepCount = gpu_paint_counter_slot(GpuPaintCounterSlot::RegionFrontierStepCount);
constexpr size_t CounterRegionAcceptedFacetCount = gpu_paint_counter_slot(GpuPaintCounterSlot::RegionAcceptedFacetCount);
constexpr size_t CounterCoverageBoundaryTestCellCount = gpu_paint_counter_slot(GpuPaintCounterSlot::CoverageBoundaryTestCellCount);
constexpr size_t CounterCoverageBoundaryRejectedCellCount = gpu_paint_counter_slot(GpuPaintCounterSlot::CoverageBoundaryRejectedCellCount);
constexpr size_t CounterRegionRejectedCellCount = gpu_paint_counter_slot(GpuPaintCounterSlot::RegionRejectedCellCount);
constexpr size_t CounterRegionCrossFacetAcceptedCount = gpu_paint_counter_slot(GpuPaintCounterSlot::RegionCrossFacetAcceptedCount);
constexpr size_t CounterRegionCrossFacetRejectedCount = gpu_paint_counter_slot(GpuPaintCounterSlot::RegionCrossFacetRejectedCount);
constexpr size_t CounterCoverageWeightedAcceptedCellCount = gpu_paint_counter_slot(GpuPaintCounterSlot::CoverageWeightedAcceptedCellCount);
constexpr size_t CounterCoverageWeightedRejectedCellCount = gpu_paint_counter_slot(GpuPaintCounterSlot::CoverageWeightedRejectedCellCount);
constexpr size_t CounterDirtyFacetOverflowCount = gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyFacetOverflowCount);
constexpr size_t CounterDirtyDomainCellOverflowCount = gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyDomainCellOverflowCount);
constexpr size_t CounterDirtyFacetClaimConflictCount = gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyFacetClaimConflictCount);
constexpr size_t CounterDirtyDomainCellClaimConflictCount = gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyDomainCellClaimConflictCount);
constexpr size_t CounterSlotCount = kGpuPaintCounterSlotCount;

constexpr uint32_t kInvalidChunkId = std::numeric_limits<uint32_t>::max();
constexpr float kGpuPaintCoverageGaussianSigmaRatio = 0.45f;
constexpr float kGpuPaintCoverageHardAcceptThreshold = 0.75f;
constexpr int kGpuPaintCoverageFalloffModeGaussianExp2 = 0;
constexpr int kGpuPaintCoverageFalloffModeHard = 2;

void delete_buffer(GLuint& buffer_id)
{
    if (buffer_id != 0) {
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &buffer_id);
        buffer_id = 0;
    }
}

void delete_texture(GLuint& texture_id)
{
    if (texture_id != 0) {
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &texture_id);
        texture_id = 0;
    }
}

void allocate_or_upload_buffer(GLenum target, GLuint& buffer_id, const void* data, size_t size_bytes, GLenum usage)
{
    if (buffer_id == 0)
        ::glGenBuffers(1, &buffer_id);

    ::Slic3r::GUI::paint_compute::BindBuffer(target, buffer_id);
    ::Slic3r::GUI::paint_compute::BufferData(target, static_cast<GLsizeiptr>(size_bytes), data, usage);
    ::Slic3r::GUI::paint_compute::BindBuffer(target, 0);
}

bool buffer_has_size(GLuint buffer_id, size_t expected_bytes)
{
    if (buffer_id == 0)
        return false;
    GLint64 actual_bytes = 0;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer_id);
    ::Slic3r::GUI::paint_compute::GetBufferParameteri64v(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_SIZE, &actual_bytes);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    return actual_bytes >= 0 && static_cast<uint64_t>(actual_bytes) == expected_bytes;
}

void ensure_texture_buffer(GLuint& texture_id, GLuint buffer_id)
{
    if (texture_id == 0)
        ::glGenTextures(1, &texture_id);

    ::glBindTexture(GL_TEXTURE_BUFFER, texture_id);
    ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, buffer_id);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
}

void sort_unique_ints(std::vector<int>& values)
{
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

void upload_counter_value(GLuint counter_buffer, size_t counter_idx, uint32_t value)
{
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, counter_buffer);
    ::Slic3r::GUI::paint_compute::BufferSubData(
        GL_SHADER_STORAGE_BUFFER,
        static_cast<GLintptr>(counter_idx * sizeof(uint32_t)),
        static_cast<GLsizeiptr>(sizeof(uint32_t)),
        &value);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void clear_uint_buffer(GLuint buffer_id, uint32_t value)
{
    if (buffer_id == 0)
        return;

    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer_id);
    ::Slic3r::GUI::paint_compute::ClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, &value);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

// Synchronous reads are intentionally confined to SparseShadow diagnostics.
// They never feed the authoritative preview/commit path. The caller issues the
// producer barrier before invoking this helper and owns output storage.
bool read_ssbo_range(GLuint buffer_id, size_t offset, size_t bytes, void* output)
{
    if (buffer_id == 0u || bytes == 0u || output == nullptr ||
        offset > static_cast<size_t>(std::numeric_limits<GLintptr>::max()) ||
        bytes > static_cast<size_t>(std::numeric_limits<GLsizeiptr>::max()))
        return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer_id);
    ::Slic3r::GUI::paint_compute::GetBufferSubData(
        GL_SHADER_STORAGE_BUFFER,
        static_cast<GLintptr>(offset),
        static_cast<GLsizeiptr>(bytes),
        output);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

GpuPaintStrokeDispatchResult fallback_result(
    GpuPaintStrokeSession&        session,
    GpuPaintPreviewFallbackReason reason)
{
    session.last_fallback_reason = reason;
    ++session.last_counters.gpu_fallback_count;

    GpuPaintStrokeDispatchResult result;
    result.sample_accepted = false;
    result.preview_updated = false;
    result.redraw_requested = false;
    result.used_gpu = false;
    result.fallback_reason = reason;
    return result;
}

// Observe reads the frozen mesh/domain snapshot and CPU geometry reference only.
// It cannot reject a sample, alter candidate lists, write GL buffers, or publish
// paint. Failure to form an observation therefore leaves the legacy dispatch
// result unchanged and is exposed solely through observation.valid=false.

// Rebuild the observation from the exact CPU replay trace only after the normal
// GL path has produced and validated its dirty delta. Preserving the begin-stroke
// metadata across reset keeps the proof tied to the same contract and base state.

} // namespace

#include "../Diagnostics/MemorySnapshot.ipp"

void GpuPaintStrokePipeline::clear_session(GpuPaintStrokeSession& session) const
{
    session.reset();
}

void GpuPaintStrokePipeline::release_mesh_resources(GpuPaintStrokeMeshResources& dst)
{
    const bool trace_release = dst.initialized;
    if (trace_release) gpu_paint_log_memory_snapshot(dst.render_mesh_resources, &dst, "stroke_release_before");
    dst.persistent_hierarchy_memory_budget = {};
    gpu_paint_persistent_hierarchy_working_release(
        dst.persistent_hierarchy_working);
    dst.persistent_hierarchy_commit_handoff_pending = false;
    dst.persistent_hierarchy_commit_handoff_direct = false;
    dst.persistent_hierarchy_commit_handoff_revision = 0u;
    dst.persistent_hierarchy_commit_handoff_logical_hash = 0u;
    dst.persistent_hierarchy_commit_handoff_structural_identity = {};
    dst.persistent_hierarchy_commit_handoff_working_revision = 0u;
    delete_buffer(dst.chunk_bbox_ssbo);
    delete_buffer(dst.chunk_meta_ssbo);
    delete_buffer(dst.chunk_facet_ids_ssbo);
    if (dst.owns_static_mesh_buffers) {
        delete_buffer(dst.mesh_vertex_ssbo);
        delete_buffer(dst.mesh_facet_index_ssbo);
        delete_buffer(dst.mesh_facet_normal_ssbo);
        delete_buffer(dst.facet_neighbor_ssbo);
    } else {
        dst.mesh_vertex_ssbo = 0;
        dst.mesh_facet_index_ssbo = 0;
        dst.mesh_facet_normal_ssbo = 0;
        dst.facet_neighbor_ssbo = 0;
    }
    delete_buffer(dst.facet_chunk_id_ssbo);
    delete_buffer(dst.chunk_candidate_epoch_ssbo);
    delete_buffer(dst.domain_cell_visit_epoch_ssbo);
    delete_texture(dst.preview_domain_cell_state_texture);
    delete_buffer(dst.preview_domain_cell_state_buffer);
    delete_buffer(dst.candidate_chunk_ssbo);
    delete_buffer(dst.covered_domain_cell_ssbo);
    delete_buffer(dst.dirty_facet_append_ssbo);
    delete_buffer(dst.dirty_facet_index_ssbo);
    delete_buffer(dst.dirty_domain_cell_append_ssbo);
    delete_buffer(dst.dirty_domain_cell_state_ssbo);
    delete_buffer(dst.dirty_domain_cell_index_ssbo);
    delete_buffer(dst.state_write_indirect_buffer);
    delete_buffer(dst.counter_ssbo);

    dst.mesh_idx = -1;
    dst.mesh_revision = 0;
    dst.domain_revision = 0;
    dst.authority_mesh_hash_valid = false;
    dst.authority_mesh_hash = 0;
    dst.authority_mesh_hash_volume_id = 0;
    dst.authority_mesh_hash_mesh_revision = 0;
    dst.authority_mesh_identity.reset();
    dst.model_annotation_timestamp = 0;
    dst.authority_annotation_token_valid = false;
    dst.authority_annotation_token = 0;
    dst.authority_annotation_token_volume_id = 0;
    dst.authority_annotation_token_commit_revision = 0;
    dst.source_facet_count = 0;
    dst.chunk_count = 0;
    dst.domain_mode = GpuPaintDomainMode::Disabled;
    dst.domain_facet_desc_count = 0;
    dst.domain_page_count = 0;
    dst.domain_cell_count = 0;
    dst.domain_neighbor_count = 0;
    dst.initialized = false;
    dst.preview_copy_required = true;
    dst.preview_matches_committed = false;
    dst.preview_commit_revision = 0;
    dst.owns_static_mesh_buffers = true;
    dst.page_native_resources = false;
    dst.page_resource_admission_supported = false;
    dst.page_acceleration_gate.reset();
    dst.cpu_mesh = nullptr;
    dst.cpu_chunk_tree = nullptr;
    dst.render_mesh_resources = nullptr;
    dst.sparse_domain = GpuPaintSparseDomainView {};
    dst.domain_facet_desc_ssbo = 0;
    dst.domain_page_desc_ssbo = 0;
    dst.domain_cell_desc_ssbo = 0;
    dst.domain_neighbor_ssbo = 0;
    dst.preview_reset_count = 0;
    dst.dispatch_count = 0;
    dst.gpu_chunk_cull_dispatch_count = 0;
    dst.gpu_chunk_cull_match_count = 0;
    dst.gpu_chunk_cull_mismatch_count = 0;
    dst.gpu_facet_coverage_dispatch_count = 0;
    dst.gpu_facet_state_write_dispatch_count = 0;
    dst.gpu_chunk_cull_ready = false;
    dst.gpu_facet_coverage_ready = false;
    dst.gpu_facet_state_write_ready = false;
    dst.legacy_state_layout_ready = false;
    dst.sparse_lookup_ready = false;
    decltype(dst.sparse_lookup_root_states){}.swap(dst.sparse_lookup_root_states);
    dst.sparse_lookup_implicit_default_roots = false;
    dst.facet_topology.reset();
    dst.hierarchy_compatibility_prewarm.reset();
    dst.hierarchy_compatibility_materialization.reset();
    dst.hierarchy_compatibility_history_materialization.reset();
    dst.hierarchy_compatibility_history_store.reset();
    dst.hierarchy_compatibility_history_annotation_timestamp = 0u;
    dst.hierarchy_compatibility_history_annotation_token = 0u;
    dst.hierarchy_compatibility_history_next_position = 0u;
    dst.hierarchy_compatibility_history_inflight_position =
        std::numeric_limits<uint8_t>::max();
    dst.hierarchy_compatibility_history_budget_retry_used = false;
    dst.hierarchy_compatibility_lane_wait.reset();
    dst.hierarchy_compatibility_exact_autostart_pending = false;
    dst.hierarchy_compatibility_auto_publish_suppressed = false;
    dst.next_sample_epoch = 1;
    decltype(dst.domain_facet_descs){}.swap(dst.domain_facet_descs);
    decltype(dst.domain_cell_facet_ids){}.swap(dst.domain_cell_facet_ids);
    dst.persistent_hierarchy_segment_geometry =
        GpuPaintPersistentHierarchySegmentGeometry {};
    dst.persistent_hierarchy_reachability_scratch.reset();
    if (trace_release) gpu_paint_log_memory_snapshot(nullptr, &dst, "stroke_release_after");
}

void GpuPaintStrokePipeline::init_mesh_resources(
    GpuPaintStrokeMeshResources& dst,
    int                          mesh_idx,
    const TriangleMesh&          mesh,
    const MeshChunkTree*         chunk_tree,
    uint64_t                     mesh_revision,
    GpuPaintMeshResources*       render_mesh_resources)
{
    release_mesh_resources(dst);

    dst.mesh_idx           = mesh_idx;
    dst.mesh_revision      = mesh_revision;
    dst.domain_revision    = render_mesh_resources != nullptr ? render_mesh_resources->domain_revision : mesh_revision;
    dst.source_facet_count = mesh.facets_count();
    dst.chunk_count        = chunk_tree != nullptr ? chunk_tree->chunks().size() : 0;
    dst.domain_mode        = render_mesh_resources != nullptr ? render_mesh_resources->domain_mode : GpuPaintDomainMode::Disabled;
    dst.domain_facet_desc_count = render_mesh_resources != nullptr ? render_mesh_resources->domain_facet_desc_count : 0;
    dst.domain_page_count       = render_mesh_resources != nullptr ? render_mesh_resources->domain_page_count : 0;
    dst.domain_cell_count       = render_mesh_resources != nullptr ? render_mesh_resources->domain_cell_count : 0;
    dst.domain_neighbor_count   = render_mesh_resources != nullptr ? render_mesh_resources->domain_neighbor_count : 0;
    dst.preview_copy_required = true;
    dst.preview_matches_committed = false;
    dst.preview_commit_revision = 0;
    dst.render_mesh_resources = render_mesh_resources;
    dst.page_native_resources = render_mesh_resources != nullptr &&
        render_mesh_resources->page_native_resources;
    dst.cpu_mesh = &mesh;
    dst.cpu_chunk_tree = chunk_tree;

    // Shared exact CPU topology supports reachability and compatibility workers.
    PaintTopologyBuildReport topology_report;
    const auto topology_result = gpu_paint_prepare_facet_region_topology(
        mesh.its, dst.facet_topology, topology_report);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_authority_topology_prepare"
            << " mesh_idx=" << dst.mesh_idx
            << " result=" << static_cast<int>(topology_result)
            << " source_facet_count=" << dst.source_facet_count;
    });
    if (render_mesh_resources != nullptr)
        dst.sparse_domain = gpu_paint_sparse_borrow_view(render_mesh_resources->sparse_domain);
    if (dst.page_native_resources) {
        dst.owns_static_mesh_buffers = false;
        dst.mesh_vertex_ssbo = render_mesh_resources->source_position_buffer;
        dst.mesh_facet_index_ssbo = render_mesh_resources->source_facet_index_buffer;
        dst.mesh_facet_normal_ssbo = render_mesh_resources->source_facet_normal_ssbo;
        const bool gl_supported = dst.page_acceleration_gate.available();
        gpu_paint_refresh_host_memory_budget("page_resource_init", 0u);
        const auto budget = gpu_paint_begin_memory_budget(0u);
        dst.page_resource_admission_supported =
            gpu_paint_page_resource_admission_supported(gl_supported, budget);
        dst.initialized = true;
        gpu_paint_log_memory_budget(budget, "page_resource_init");
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_stroke_resource_init mesh_idx=" << mesh_idx
                << " source_facets=" << dst.source_facet_count
                << " resource_layout=page_authority legacy_scratch_bytes=0"
                << " shared_static_mesh_buffers=1"
                << " page_gl_supported=" << gl_supported
                << " page_gl_reason=" << dst.page_acceleration_gate.reason()
                << " page_budget_bytes=" << budget.budget_bytes
                << " page_mesh_ready=" << is_page_mesh_ready(dst);
        });
        gpu_paint_log_memory_snapshot(dst.render_mesh_resources, &dst,
            "stroke_resources_initialized");
        return;
    }
    dst.domain_facet_desc_ssbo = render_mesh_resources != nullptr ? render_mesh_resources->domain_facet_desc_ssbo : 0;
    dst.domain_page_desc_ssbo  = render_mesh_resources != nullptr ? render_mesh_resources->domain_page_desc_ssbo : 0;
    dst.domain_cell_desc_ssbo  = render_mesh_resources != nullptr ? render_mesh_resources->domain_cell_desc_ssbo : 0;
    dst.domain_neighbor_ssbo   = render_mesh_resources != nullptr ? render_mesh_resources->domain_neighbor_ssbo : 0;
    if (render_mesh_resources != nullptr)
        dst.domain_facet_descs = render_mesh_resources->domain_facet_descs;
    if (gpu_paint_domain_mode_uses_implicit_source_facets(dst.domain_mode)) {
        dst.domain_cell_facet_ids.clear();
    } else {
        dst.domain_cell_facet_ids.assign(dst.domain_cell_count, 0u);
    }
    if (render_mesh_resources != nullptr && !gpu_paint_domain_mode_uses_implicit_source_facets(dst.domain_mode)) {
        const size_t copy_count = std::min(dst.domain_cell_facet_ids.size(), render_mesh_resources->domain_cell_descs.size());
        for (size_t cell_idx = 0; cell_idx < copy_count; ++cell_idx)
            dst.domain_cell_facet_ids[cell_idx] = render_mesh_resources->domain_cell_descs[cell_idx].facet_id;
    }

    const bool share_static_mesh_buffers = render_mesh_resources != nullptr &&
        render_mesh_resources->source_position_buffer != 0 &&
        render_mesh_resources->source_facet_index_buffer != 0 &&
        render_mesh_resources->source_facet_normal_ssbo != 0 &&
        render_mesh_resources->facet_neighbor_ssbo != 0;

    std::vector<float> mesh_facet_normals;
    std::vector<float> mesh_positions;
    std::vector<uint32_t> facet_indices;
    std::vector<GpuPaintFacetNeighborRecord> facet_neighbors;

    if (share_static_mesh_buffers) {
        dst.owns_static_mesh_buffers = false;
        dst.mesh_vertex_ssbo = render_mesh_resources->source_position_buffer;
        dst.mesh_facet_index_ssbo = render_mesh_resources->source_facet_index_buffer;
        dst.mesh_facet_normal_ssbo = render_mesh_resources->source_facet_normal_ssbo;
        dst.facet_neighbor_ssbo = render_mesh_resources->facet_neighbor_ssbo;
    } else {
        dst.owns_static_mesh_buffers = true;
        const std::vector<Vec3f> cpu_face_normals = its_face_normals(mesh.its);
        mesh_facet_normals.reserve(cpu_face_normals.size() * 3);
        for (const Vec3f& normal : cpu_face_normals) {
            mesh_facet_normals.emplace_back(normal.x());
            mesh_facet_normals.emplace_back(normal.y());
            mesh_facet_normals.emplace_back(normal.z());
        }

        mesh_positions.reserve(mesh.its.vertices.size() * 3);
        for (const Vec3f& v : mesh.its.vertices) {
            mesh_positions.emplace_back(v.x());
            mesh_positions.emplace_back(v.y());
            mesh_positions.emplace_back(v.z());
        }

        facet_indices.reserve(dst.source_facet_count * 3);
        for (const Vec3i32& face : mesh.its.indices) {
            facet_indices.emplace_back(static_cast<uint32_t>(face[0]));
            facet_indices.emplace_back(static_cast<uint32_t>(face[1]));
            facet_indices.emplace_back(static_cast<uint32_t>(face[2]));
        }

        const std::vector<Vec3i32> face_neighbors = its_face_neighbors(mesh.its);
        facet_neighbors.assign(std::max<size_t>(size_t(1), dst.source_facet_count), GpuPaintFacetNeighborRecord());
        for (size_t facet_idx = 0; facet_idx < std::min(face_neighbors.size(), dst.source_facet_count); ++facet_idx) {
            GpuPaintFacetNeighborRecord& record = facet_neighbors[facet_idx];
            record.neighbor[0] = face_neighbors[facet_idx](0);
            record.neighbor[1] = face_neighbors[facet_idx](1);
            record.neighbor[2] = face_neighbors[facet_idx](2);
        }
    }

    std::vector<uint32_t> facet_chunk_ids(std::max<size_t>(size_t(1), dst.source_facet_count), kInvalidChunkId);
    std::vector<GpuPaintChunkBBoxRecord> chunk_bboxes(std::max<size_t>(size_t(1), dst.chunk_count));
    std::vector<GpuPaintChunkMetaRecord> chunk_meta(std::max<size_t>(size_t(1), dst.chunk_count));
    std::vector<uint32_t>                chunk_facet_ids;
    chunk_facet_ids.reserve(dst.source_facet_count);

    if (chunk_tree != nullptr) {
        const std::vector<PaintChunk>& chunks = chunk_tree->chunks();
        for (size_t chunk_idx = 0; chunk_idx < chunks.size(); ++chunk_idx) {
            const PaintChunk& chunk = chunks[chunk_idx];
            GpuPaintChunkBBoxRecord& bbox_record = chunk_bboxes[chunk_idx];
            GpuPaintChunkMetaRecord& meta_record = chunk_meta[chunk_idx];

            bbox_record.bmin[0] = static_cast<float>(chunk.bbox_local.min(0));
            bbox_record.bmin[1] = static_cast<float>(chunk.bbox_local.min(1));
            bbox_record.bmin[2] = static_cast<float>(chunk.bbox_local.min(2));
            bbox_record.bmin[3] = 0.0f;
            bbox_record.bmax[0] = static_cast<float>(chunk.bbox_local.max(0));
            bbox_record.bmax[1] = static_cast<float>(chunk.bbox_local.max(1));
            bbox_record.bmax[2] = static_cast<float>(chunk.bbox_local.max(2));
            bbox_record.bmax[3] = 0.0f;

            meta_record.facet_offset = static_cast<uint32_t>(chunk_facet_ids.size());
            meta_record.facet_count  = static_cast<uint32_t>(chunk.facet_indices.size());
            for (const int facet_idx : chunk.facet_indices)
                chunk_facet_ids.emplace_back(static_cast<uint32_t>(std::max(facet_idx, 0)));
        }

        const std::vector<uint32_t>& tree_facet_to_chunk = chunk_tree->facet_to_chunk();
        for (size_t facet_idx = 0; facet_idx < std::min(tree_facet_to_chunk.size(), dst.source_facet_count); ++facet_idx)
            facet_chunk_ids[facet_idx] = tree_facet_to_chunk[facet_idx];
    }

    const size_t chunk_bbox_bytes         = std::max<size_t>(size_t(1), dst.chunk_count) * sizeof(GpuPaintChunkBBoxRecord);
    const size_t chunk_meta_bytes         = std::max<size_t>(size_t(1), dst.chunk_count) * sizeof(GpuPaintChunkMetaRecord);
    const size_t chunk_facet_ids_bytes    = std::max<size_t>(size_t(1), chunk_facet_ids.size()) * sizeof(uint32_t);
    const size_t candidate_chunk_bytes    = std::max<size_t>(size_t(1), dst.chunk_count) * sizeof(uint32_t);
    const size_t chunk_epoch_bytes        = std::max<size_t>(size_t(1), dst.chunk_count) * sizeof(uint32_t);
    const size_t facet_state_bytes        = std::max<size_t>(size_t(1), dst.source_facet_count) * sizeof(uint32_t);
    const size_t preview_cell_state_bytes = std::max<size_t>(size_t(1), dst.domain_cell_count) * sizeof(uint32_t);
    const size_t facet_neighbor_bytes     = std::max<size_t>(size_t(1), dst.source_facet_count) * sizeof(GpuPaintFacetNeighborRecord);
    const size_t domain_cell_bytes        = std::max<size_t>(size_t(1), std::max(dst.domain_cell_count, dst.source_facet_count)) * sizeof(uint32_t);
    const size_t counter_bytes            = CounterSlotCount * sizeof(uint32_t);

    const std::array<uint32_t, 3> initial_dispatch_args = { 1u, 1u, 1u };
    std::vector<uint32_t> zero_chunk_epochs(std::max<size_t>(size_t(1), dst.chunk_count), 0u);
    std::vector<uint32_t> zero_domain_cell_visits(std::max<size_t>(size_t(1), std::max(dst.domain_cell_count, dst.source_facet_count)), 0u);
    std::vector<uint32_t> zero_counters(CounterSlotCount, 0u);

    allocate_or_upload_buffer(
        GL_SHADER_STORAGE_BUFFER,
        dst.chunk_bbox_ssbo,
        chunk_bboxes.empty() ? nullptr : chunk_bboxes.data(),
        chunk_bbox_bytes,
        GL_STATIC_DRAW);
    allocate_or_upload_buffer(
        GL_SHADER_STORAGE_BUFFER,
        dst.chunk_meta_ssbo,
        chunk_meta.empty() ? nullptr : chunk_meta.data(),
        chunk_meta_bytes,
        GL_STATIC_DRAW);
    allocate_or_upload_buffer(
        GL_SHADER_STORAGE_BUFFER,
        dst.chunk_facet_ids_ssbo,
        chunk_facet_ids.empty() ? nullptr : chunk_facet_ids.data(),
        chunk_facet_ids_bytes,
        GL_STATIC_DRAW);
    if (dst.owns_static_mesh_buffers) {
        allocate_or_upload_buffer(
            GL_SHADER_STORAGE_BUFFER,
            dst.mesh_vertex_ssbo,
            mesh_positions.empty() ? nullptr : mesh_positions.data(),
            std::max<size_t>(size_t(1), mesh_positions.size()) * sizeof(float),
            GL_STATIC_DRAW);
        allocate_or_upload_buffer(
            GL_SHADER_STORAGE_BUFFER,
            dst.mesh_facet_index_ssbo,
            facet_indices.empty() ? nullptr : facet_indices.data(),
            std::max<size_t>(size_t(1), facet_indices.size()) * sizeof(uint32_t),
            GL_STATIC_DRAW);
        allocate_or_upload_buffer(
            GL_SHADER_STORAGE_BUFFER,
            dst.facet_neighbor_ssbo,
            facet_neighbors.empty() ? nullptr : facet_neighbors.data(),
            facet_neighbor_bytes,
            GL_STATIC_DRAW);
        allocate_or_upload_buffer(
            GL_SHADER_STORAGE_BUFFER,
            dst.mesh_facet_normal_ssbo,
            mesh_facet_normals.empty() ? nullptr : mesh_facet_normals.data(),
            std::max<size_t>(size_t(1), mesh_facet_normals.size()) * sizeof(float),
            GL_STATIC_DRAW);
    }
    allocate_or_upload_buffer(
        GL_SHADER_STORAGE_BUFFER,
        dst.facet_chunk_id_ssbo,
        facet_chunk_ids.empty() ? nullptr : facet_chunk_ids.data(),
        facet_state_bytes,
        GL_STATIC_DRAW);
    allocate_or_upload_buffer(
        GL_TEXTURE_BUFFER,
        dst.preview_domain_cell_state_buffer,
        nullptr,
        preview_cell_state_bytes,
        GL_DYNAMIC_DRAW);
    ensure_texture_buffer(dst.preview_domain_cell_state_texture, dst.preview_domain_cell_state_buffer);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.candidate_chunk_ssbo, nullptr, candidate_chunk_bytes, GL_DYNAMIC_DRAW);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.chunk_candidate_epoch_ssbo, zero_chunk_epochs.data(), chunk_epoch_bytes, GL_DYNAMIC_DRAW);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.domain_cell_visit_epoch_ssbo, zero_domain_cell_visits.data(), domain_cell_bytes, GL_DYNAMIC_DRAW);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.covered_domain_cell_ssbo, nullptr, domain_cell_bytes, GL_DYNAMIC_DRAW);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.dirty_facet_append_ssbo, nullptr, facet_state_bytes, GL_DYNAMIC_DRAW);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.dirty_facet_index_ssbo, nullptr, facet_state_bytes, GL_DYNAMIC_DRAW);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.dirty_domain_cell_append_ssbo, nullptr, preview_cell_state_bytes, GL_DYNAMIC_DRAW);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.dirty_domain_cell_state_ssbo, nullptr, preview_cell_state_bytes, GL_DYNAMIC_DRAW);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.dirty_domain_cell_index_ssbo, nullptr, preview_cell_state_bytes, GL_DYNAMIC_DRAW);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.state_write_indirect_buffer, initial_dispatch_args.data(), sizeof(initial_dispatch_args), GL_DYNAMIC_DRAW);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.counter_ssbo, zero_counters.data(), counter_bytes, GL_DYNAMIC_DRAW);

    dst.initialized = true;
    dst.gpu_chunk_cull_ready = dst.chunk_count > 0 &&
                               dst.chunk_bbox_ssbo != 0 &&
                               dst.candidate_chunk_ssbo != 0 &&
                               dst.counter_ssbo != 0;
    const bool uses_implicit_source_facets = gpu_paint_domain_mode_uses_implicit_source_facets(dst.domain_mode);
    const bool domain_access_ready = uses_implicit_source_facets ?
        (dst.facet_neighbor_ssbo != 0 && dst.domain_cell_count == dst.source_facet_count && dst.domain_cell_count > 0) :
        (dst.domain_facet_desc_ssbo != 0 &&
         dst.domain_cell_desc_ssbo != 0 &&
         dst.domain_neighbor_ssbo != 0 &&
         dst.domain_facet_desc_count > 0 &&
         dst.domain_cell_count > 0);

    dst.gpu_facet_coverage_ready = dst.chunk_count > 0 &&
                                   dst.mesh_vertex_ssbo != 0 &&
                                   dst.mesh_facet_index_ssbo != 0 &&
                                   dst.mesh_facet_normal_ssbo != 0 &&
                                   dst.facet_chunk_id_ssbo != 0 &&
                                   dst.candidate_chunk_ssbo != 0 &&
                                   dst.chunk_candidate_epoch_ssbo != 0 &&
                                   dst.domain_cell_visit_epoch_ssbo != 0 &&
                                   dst.covered_domain_cell_ssbo != 0 &&
                                   domain_access_ready &&
                                   dst.counter_ssbo != 0 &&
                                   dst.state_write_indirect_buffer != 0;
    dst.legacy_state_layout_ready = dst.preview_domain_cell_state_buffer != 0 &&
                                      dst.covered_domain_cell_ssbo != 0 &&
                                      dst.dirty_facet_append_ssbo != 0 &&
                                      dst.dirty_facet_index_ssbo != 0 &&
                                      dst.dirty_domain_cell_append_ssbo != 0 &&
                                      dst.dirty_domain_cell_state_ssbo != 0 &&
                                      dst.dirty_domain_cell_index_ssbo != 0 &&
                                      (uses_implicit_source_facets || dst.domain_cell_desc_ssbo != 0) &&
                                      dst.state_write_indirect_buffer != 0 &&
                                      dst.counter_ssbo != 0;
    dst.sparse_lookup_ready = dst.sparse_domain.resident &&
                              dst.sparse_domain.admission_supported &&
                              dst.sparse_domain.mesh_revision == dst.mesh_revision &&
                              dst.sparse_domain.domain_revision == dst.domain_revision &&
                              dst.sparse_domain.root_count == dst.source_facet_count &&
                              dst.sparse_domain.root_link_ssbo != 0u &&
                              dst.sparse_domain.child_block_pool_ssbo != 0u &&
                              dst.sparse_domain.pool_metadata_ssbo != 0u &&
                              dst.sparse_domain.root_state_buffer != 0u;

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_stroke_resource_init"
            << " mesh_idx=" << mesh_idx
            << " source_facets=" << dst.source_facet_count
            << " domain_mode=" << gpu_paint_domain_mode_name(dst.domain_mode)
            << " domain_cell_count=" << dst.domain_cell_count
            << " chunk_count=" << dst.chunk_count
            << " uses_implicit_source_facets=" << uses_implicit_source_facets
            << " shared_static_mesh_buffers=" << (!dst.owns_static_mesh_buffers)
            << " domain_access_ready=" << domain_access_ready
            << " gpu_chunk_cull_ready=" << dst.gpu_chunk_cull_ready
            << " gpu_facet_coverage_ready=" << dst.gpu_facet_coverage_ready
            << " gpu_facet_state_write_ready=" << dst.gpu_facet_state_write_ready
            << " sparse_lookup_ready=" << dst.sparse_lookup_ready
            << " sparse_root_count=" << dst.sparse_domain.root_count
            << " sparse_child_block_capacity=" << dst.sparse_domain.child_block_capacity
            << " facet_neighbor_ssbo_ready=" << (dst.facet_neighbor_ssbo != 0)
            << " domain_facet_desc_ssbo_ready=" << (dst.domain_facet_desc_ssbo != 0)
            << " domain_cell_desc_ssbo_ready=" << (dst.domain_cell_desc_ssbo != 0)
            << " domain_neighbor_ssbo_ready=" << (dst.domain_neighbor_ssbo != 0);
    });
    gpu_paint_log_memory_snapshot(dst.render_mesh_resources, &dst, "stroke_resources_initialized");
}

bool gpu_paint_page_borrowed_geometry_matches(
    const GpuPaintStrokeMeshResources& src, const GpuPaintMeshResources& owner) noexcept
{
    return src.page_native_resources && !src.owns_static_mesh_buffers && owner.page_native_resources &&
        owner.initialized && src.render_mesh_resources == &owner &&
        src.sparse_domain.phase0_owner == &owner &&
        src.sparse_domain.owner == &owner.sparse_domain &&
        src.mesh_idx == owner.mesh_idx && src.mesh_revision != 0u &&
        src.mesh_revision == owner.mesh_revision && src.domain_revision != 0u &&
        src.domain_revision == owner.domain_revision &&
        src.source_facet_count != 0u && src.source_facet_count == owner.source_facet_count &&
        src.mesh_vertex_ssbo != 0u && src.mesh_vertex_ssbo == owner.source_position_buffer &&
        src.mesh_facet_index_ssbo != 0u && src.mesh_facet_index_ssbo == owner.source_facet_index_buffer &&
        src.mesh_facet_normal_ssbo != 0u && src.mesh_facet_normal_ssbo == owner.source_facet_normal_ssbo &&
        owner.source_position_tbo_texture != 0u && owner.source_facet_index_tbo_texture != 0u &&
        owner.source_facet_normal_tbo_texture != 0u;
}

bool GpuPaintStrokePipeline::is_page_mesh_ready(const GpuPaintStrokeMeshResources& src) const
{
    return src.initialized && src.page_resource_admission_supported &&
        src.page_acceleration_gate.available() && src.cpu_mesh != nullptr &&
        src.source_facet_count <= std::numeric_limits<uint32_t>::max() &&
        src.cpu_mesh->facets_count() == src.source_facet_count &&
        src.facet_topology != nullptr && src.facet_topology->facet_count() == src.source_facet_count &&
        src.render_mesh_resources != nullptr &&
        gpu_paint_page_borrowed_geometry_matches(src, *src.render_mesh_resources);
}

bool GpuPaintStrokePipeline::is_mesh_ready(const GpuPaintStrokeMeshResources& src) const
{
    if (src.page_native_resources)
        return is_page_mesh_ready(src);
    return src.initialized &&
           src.preview_domain_cell_state_buffer != 0 &&
           src.preview_domain_cell_state_texture != 0 &&
           src.gpu_facet_coverage_ready && src.legacy_state_layout_ready;
}

bool GpuPaintStrokePipeline::begin_stroke(
    GpuPaintStrokeMeshResources& dst,
    GpuPaintStrokeSession&       session,
    const std::vector<uint32_t>& committed_facet_states,
    const std::vector<uint32_t>& committed_domain_cell_states,
    uint64_t                     stroke_id,
    const GpuPaintResolvedPath&  resolved_path,
    const SurfacePaintTransformMetric& transform_metric,
    uint64_t                     base_commit_revision,
    GpuPaintWorkingOperation      operation,
    const GpuPaintCanonicalPageBaseline& authority_page_baseline,
    uint64_t sibling_resident_bytes) const
{
    session.reset();
    // Backend and capability selection is frozen before any sample is accepted.
    if (!is_mesh_ready(dst) || !resolved_path.gpu_preview_enabled ||
        !gpu_paint_resolved_path_is_legal(resolved_path) || !transform_metric.valid ||
        (operation != GpuPaintWorkingOperation::Brush && operation != GpuPaintWorkingOperation::HeightRange &&
         operation != GpuPaintWorkingOperation::RegionCells))
        return false;
    GpuPaintResolvedPath frozen_path = resolved_path;

    // Failed sparse admission rejects GPU before input; the caller may select CPU.
    frozen_path = apply_gpu_paint_stroke_resource_admission(frozen_path,
        dst.sparse_lookup_ready, is_page_mesh_ready(dst));

    const bool uses_working_evidence =
        gpu_paint_uses_working_commit_evidence(frozen_path);
    // Only the Page authority backend accepts GPU input. CPU selection remains
    // a caller decision before this session captures any samples.
    if (!uses_working_evidence)
        return false;

    assert(gpu_paint_resolved_path_is_legal(frozen_path));

    session.active               = true;
    session.mesh_idx             = dst.mesh_idx;
    session.stroke_id            = stroke_id;
    session.resolved_path        = frozen_path;
    session.working_operation    = operation;
    session.sibling_resident_bytes = sibling_resident_bytes;
    session.mesh_revision        = dst.mesh_revision;
    session.domain_revision      = dst.domain_revision;
    session.base_commit_revision = base_commit_revision;
    // Freeze the exact Page predecessor for all qualified operations, including
    // fill/gap-fill cells. Admission below also verifies the exact staged owner.
    if (gpu_paint_working_operation_page_authority_enabled(operation) &&
        authority_page_baseline.valid() &&
        authority_page_baseline.root_count == dst.source_facet_count &&
        authority_page_baseline.semantic_identity.root_count ==
            dst.source_facet_count &&
        authority_page_baseline.revision.mesh_revision ==
            session.mesh_revision &&
        authority_page_baseline.revision.domain_revision ==
            session.domain_revision &&
        authority_page_baseline.revision.commit_revision ==
            session.base_commit_revision)
        session.authority_page_baseline = authority_page_baseline;
    session.transform_metric     = transform_metric;
    session.precision_contract   = surface_paint_default_precision_contract();
    if (operation == GpuPaintWorkingOperation::HeightRange)
        session.precision_contract.epsilon_abs = 0.1f;
    dst.sparse_domain.telemetry.max_lod = session.precision_contract.max_lod;
    const bool hierarchy_authority =
        frozen_path.rollout_stage == GpuPaintHierarchyRolloutStage::HierarchyAuthority &&
        frozen_path.commit == CommitBackend::StructuralStore;
    const GpuPaintMeshResources* phase0_owner =
        dst.sparse_domain.phase0_owner;
    const bool exact_uniform_source = phase0_owner != nullptr &&
        &phase0_owner->sparse_domain == dst.sparse_domain.owner &&
        phase0_owner->mesh_revision == session.mesh_revision &&
        phase0_owner->domain_revision == session.domain_revision &&
        !phase0_owner->has_mixed_source_facets;
    dst.sparse_lookup_implicit_default_roots =
        hierarchy_authority && !dst.sparse_hierarchy_store.initialized &&
        exact_uniform_source &&
        committed_facet_states.size() == dst.source_facet_count &&
        std::all_of(committed_facet_states.begin(),
                    committed_facet_states.end(), [](uint32_t state) {
                        return state == static_cast<uint32_t>(
                            SurfacePaintState::Unpainted);
                    });
    if (dst.sparse_lookup_implicit_default_roots ||
        (hierarchy_authority && dst.sparse_hierarchy_store.initialized))
        dst.sparse_lookup_root_states.clear();
    else if (committed_facet_states.size() == dst.source_facet_count)
        dst.sparse_lookup_root_states = committed_facet_states;
    else
        dst.sparse_lookup_root_states.clear();

    if (!session.authority_page_baseline.valid() && dst.render_mesh_resources != nullptr &&
        gpu_paint_working_operation_page_authority_enabled(operation))
        session.authority_page_baseline = prepare_implicit_default_page_source(
            *dst.render_mesh_resources, dst, committed_facet_states,
            session.base_commit_revision, session.stroke_id);

    const auto same_page_baseline = [](const GpuPaintCanonicalPageBaseline& lhs,
                                       const GpuPaintCanonicalPageBaseline& rhs) {
        return lhs.valid() && rhs.valid() && lhs.revision == rhs.revision &&
            lhs.semantic_identity == rhs.semantic_identity && lhs.root_count == rhs.root_count &&
            lhs.default_state == rhs.default_state && lhs.receipt == rhs.receipt &&
            lhs.archive == rhs.archive && lhs.canonical_source == rhs.canonical_source &&
            lhs.page_authority == rhs.page_authority &&
            lhs.cpu_store_fallback_available == rhs.cpu_store_fallback_available;
    };
    const auto freeze_page_source = [&]() {
        const auto residency = dst.render_mesh_resources != nullptr ?
            dst.render_mesh_resources->paged_store_residency : nullptr;
        if (residency == nullptr)
            return false;
        const auto status = residency->poll();
        if (status != GpuPaintPagedStoreResidencyStatus::Ready &&
            status != GpuPaintPagedStoreResidencyStatus::Pending)
            return false;
        const auto baseline = status == GpuPaintPagedStoreResidencyStatus::Ready ?
            residency->page_baseline() : residency->staged_page_baseline();
        const auto owner = residency->canonical_store_owner();
        if (!baseline.valid() || owner == nullptr || owner->page_authority_circuit_broken() ||
            !same_page_baseline(baseline, owner->current_page_baseline()) ||
            (session.authority_page_baseline.valid() &&
             !same_page_baseline(baseline, session.authority_page_baseline)) ||
            baseline.root_count != dst.source_facet_count ||
            baseline.semantic_identity.root_count != dst.source_facet_count ||
            baseline.revision.mesh_revision != session.mesh_revision ||
            baseline.revision.domain_revision != session.domain_revision ||
            baseline.revision.commit_revision != session.base_commit_revision)
            return false;
        session.authority_page_baseline = baseline;
        // Pending residency has a complete immutable predecessor already. Keep
        // Page authority sticky while the first dispatch waits for GL readiness.
        session.persistent_hierarchy_page_native_fast_path = true;
        return true;
    };
    bool page_source_frozen = freeze_page_source();
    if (!page_source_frozen && !session.authority_page_baseline.valid() &&
        dst.render_mesh_resources != nullptr) {
        const auto existing = dst.render_mesh_resources->paged_store_residency;
        const bool projection_pending = existing != nullptr &&
            existing->status() == GpuPaintPagedStoreResidencyStatus::Pending;
        const auto existing_owner = existing != nullptr ? existing->canonical_store_owner() : nullptr;
        const bool published_page_authority = existing_owner != nullptr &&
            existing_owner->page_authority_active();
        // A Store projection may not have its Page receipt yet. Retain that
        // attempt; the caller queues this gesture and retries before dispatch.
        if (!projection_pending && !published_page_authority) {
            if (!dst.sparse_hierarchy_store.initialized &&
                prepare_authority_baseline(dst, session) &&
                session.authority_baseline_status.baseline_ready &&
                dst.source_facet_count <= std::numeric_limits<uint32_t>::max()) {
                SurfacePaintRevision revision;
                revision.mesh_revision = session.mesh_revision;
                revision.domain_revision = session.domain_revision;
                revision.commit_revision = session.base_commit_revision;
                SurfacePaintSparseStructuralStore initial_store;
                if (SurfacePaintSparseStructuralStore::build(
                        revision, gpu_paint_sparse_hierarchy_node_budget(),
                        dst.authority_baseline, initial_store) ==
                    SurfacePaintSparseStructuralStoreStatus::Applied) {
                    dst.sparse_hierarchy_store.store = std::move(initial_store);
                    dst.sparse_hierarchy_store.initialized = true;
                    dst.sparse_hierarchy_store.facet_count =
                        static_cast<uint32_t>(dst.source_facet_count);
                    ++dst.sparse_hierarchy_store.reseed_count;
                }
            }
            if (dst.sparse_hierarchy_store.initialized)
                (void)stage_persistent_hierarchy_preview(
                    *dst.render_mesh_resources, dst, session.base_commit_revision);
            page_source_frozen = freeze_page_source();
        }
    }
    if (!page_source_frozen) {
        const auto residency = dst.render_mesh_resources != nullptr ?
            dst.render_mesh_resources->paged_store_residency : nullptr;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_stroke_admission mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=" << (residency != nullptr &&
                    residency->status() == GpuPaintPagedStoreResidencyStatus::Pending ?
                        "source_pending" : "rejected")
                << " accepted_samples=0";
        });
        session.reset();
        return false;
    }

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_path_resolved"
            << " stroke_id=" << session.stroke_id
            << " paint_contract_version=" << session.resolved_path.contract_version
            << " gpu_annotation_target=" << surface_paint_annotation_target_name(session.resolved_path.annotation_target)
            << " gpu_precision_backend=" << gpu_paint_precision_mode_name(session.resolved_path.precision)
            << " gpu_domain_backend=" << gpu_paint_domain_backend_name(session.resolved_path.domain)
            << " gpu_topology_backend=" << gpu_paint_topology_backend_name(session.resolved_path.topology)
            << " gpu_coverage_backend=" << gpu_paint_coverage_backend_name(session.resolved_path.coverage)
            << " gpu_commit_backend=" << gpu_paint_commit_backend_name(session.resolved_path.commit)
            << " gpu_readback_backend=" << gpu_paint_readback_backend_name(session.resolved_path.readback)
            << " gpu_render_backend=" << gpu_paint_render_backend_name(session.resolved_path.render)
            << " gpu_rollout_stage=" << gpu_paint_hierarchy_rollout_stage_name(session.resolved_path.rollout_stage)
            << " gpu_path_fallback_reason=" << gpu_paint_path_fallback_reason_name(session.resolved_path.fallback_reason)
            << " gpu_path_downgraded=" << (session.resolved_path.downgraded ? 1 : 0)
            << " precision_contract_version=" << session.precision_contract.contract_version
            << " sparse_lookup_max_depth=" << session.precision_contract.max_lod
            << " mesh_revision=" << session.mesh_revision
            << " domain_revision=" << session.domain_revision
            << " base_commit_revision=" << session.base_commit_revision
            << " page_authority_baseline_frozen="
            << PaintProfiling::bool_flag(
                   session.authority_page_baseline.valid())
            << " page_authority_visible_hash="
            << session.authority_page_baseline.semantic_identity.visible_hash;
    });

    // Reuse only a buffer whose exact content has already been accepted by the
    // current synchronous legacy-compatible commit revision. This prevents a
    // cancelled or failed stroke from leaking speculative labels into the next
    // stroke while avoiding a full CPU vector rebuild between successful ones.
    const bool reuse_committed_preview =
        !dst.preview_copy_required && dst.preview_matches_committed &&
        dst.preview_commit_revision == base_commit_revision;
    const bool restore_legacy_preview = !hierarchy_authority;
    if (restore_legacy_preview && !reuse_committed_preview) {
        std::vector<uint32_t> preview_domain_cell_states;
        if (committed_domain_cell_states.size() == dst.domain_cell_count) {
            preview_domain_cell_states = committed_domain_cell_states;
        } else if (gpu_paint_domain_mode_uses_implicit_source_facets(dst.domain_mode)) {
            preview_domain_cell_states.assign(dst.domain_cell_count, 0u);
            const size_t cell_count = std::min(preview_domain_cell_states.size(), committed_facet_states.size());
            std::copy_n(committed_facet_states.begin(), static_cast<ptrdiff_t>(cell_count), preview_domain_cell_states.begin());
        } else {
            preview_domain_cell_states.assign(dst.domain_cell_count, 0u);
            const size_t cell_count = std::min(preview_domain_cell_states.size(), dst.domain_cell_facet_ids.size());
            for (size_t cell_idx = 0; cell_idx < cell_count; ++cell_idx) {
                const uint32_t facet_idx = dst.domain_cell_facet_ids[cell_idx];
                if (static_cast<size_t>(facet_idx) < committed_facet_states.size())
                    preview_domain_cell_states[cell_idx] = committed_facet_states[static_cast<size_t>(facet_idx)];
            }
        }

        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, dst.preview_domain_cell_state_buffer);
        ::Slic3r::GUI::paint_compute::BufferData(
            GL_TEXTURE_BUFFER,
            static_cast<GLsizeiptr>(std::max<size_t>(size_t(1), preview_domain_cell_states.size()) * sizeof(uint32_t)),
            preview_domain_cell_states.empty() ? nullptr : preview_domain_cell_states.data(),
            GL_DYNAMIC_DRAW);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, 0);
        ensure_texture_buffer(dst.preview_domain_cell_state_texture, dst.preview_domain_cell_state_buffer);

        dst.preview_copy_required = false;
        dst.preview_matches_committed = true;
        dst.preview_commit_revision = base_commit_revision;
        ++dst.preview_reset_count;
    }
    // This per-stroke telemetry is intentionally emitted at the GL boundary so
    // manual P4-W1 verification can distinguish a safe reuse from a forced
    // CPU snapshot restoration after cancellation or a failed commit.
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_preview_working_state"
            << " stroke_id=" << stroke_id
            << " reused_committed_state=" << PaintProfiling::bool_flag(reuse_committed_preview)
            << " legacy_restore_skipped="
            << PaintProfiling::bool_flag(!restore_legacy_preview)
            << " base_commit_revision=" << base_commit_revision
            << " preview_commit_revision=" << dst.preview_commit_revision
            << " preview_reset_count=" << dst.preview_reset_count;
    });
    if (!dst.page_native_resources) {
        const std::array<uint32_t, CounterSlotCount> zero_counters {};
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, dst.counter_ssbo);
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(sizeof(zero_counters)), zero_counters.data());
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

        if (dst.dirty_facet_index_ssbo != 0) {
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, dst.dirty_facet_index_ssbo);
            ::Slic3r::GUI::paint_compute::ClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, &kGpuPaintDirtySlotInvalid);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        }
        if (dst.dirty_domain_cell_index_ssbo != 0) {
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, dst.dirty_domain_cell_index_ssbo);
            ::Slic3r::GUI::paint_compute::ClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, &kGpuPaintDirtySlotInvalid);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        }
        dst.next_sample_epoch = 1;
        clear_uint_buffer(dst.chunk_candidate_epoch_ssbo, 0u);
        clear_uint_buffer(dst.domain_cell_visit_epoch_ssbo, 0u);
    }

    auto& baseline_status = session.authority_baseline_status;
    baseline_status.enabled = true;
    baseline_status.baseline_ready = true;
    baseline_status.baseline_reused = true;
    baseline_status.explicit_nodes_before = static_cast<size_t>(std::min<uint64_t>(
        session.authority_page_baseline.semantic_identity.logical_node_count,
        std::numeric_limits<size_t>::max()));
    baseline_status.logical_hash_before = session.authority_page_baseline.semantic_identity.visible_hash;
    session.authority_baseline_shared.reset();
    begin_persistent_hierarchy_working(dst, session);
    if (session.persistent_hierarchy_working_failed) {
        cancel_persistent_hierarchy_working(dst, session);
        session.reset();
        return false;
    }

    gpu_paint_log_memory_snapshot(dst.render_mesh_resources, &dst, "stroke_begin", session.stroke_id, &session);
    return true;
}

GpuPaintStrokeDispatchResult GpuPaintStrokePipeline::dispatch_brush_sample(
    GpuPaintStrokeMeshResources&     dst,
    GpuPaintStrokeSession&           session,
    const GpuPaintStrokeBrushSample& sample,
    const TriangleSelector::Cursor&  /*preview_cursor*/,
    const std::vector<int>*          /*candidate_chunks*/,
    std::vector<int>*                resolved_candidate_chunks,
    bool                             defer_hierarchy_dispatch) const
{
    if (!session.active)
        return fallback_result(session, GpuPaintPreviewFallbackReason::SessionInactive);

    if (session.mesh_idx != dst.mesh_idx || !is_mesh_ready(dst))
        return fallback_result(session, GpuPaintPreviewFallbackReason::MeshNotReady);

    const bool hierarchy_authority =
        session.resolved_path.rollout_stage ==
            GpuPaintHierarchyRolloutStage::HierarchyAuthority &&
        session.resolved_path.commit == CommitBackend::StructuralStore;
    if (!hierarchy_authority || !session.persistent_hierarchy_page_native_fast_path)
        return fallback_result(session, GpuPaintPreviewFallbackReason::MeshNotReady);

    GpuPaintStrokeDispatchResult result;
    if (session.working_operation == GpuPaintWorkingOperation::HeightRange &&
        session.persistent_hierarchy_working_requested &&
        !session.persistent_hierarchy_working_failed &&
        !session.persistent_hierarchy_capacity_blocked &&
        session.persistent_hierarchy_latest_accepted_sample_serial != 0u &&
        !session.cpu_replay_samples.empty() &&
        gpu_paint_height_samples_equivalent(session.cpu_replay_samples.back(),
            sample, session.transform_metric)) {
        const uint64_t previous_ready = session.persistent_hierarchy_latest_ready_serial;
        const uint64_t previous_publication = gpu_paint_persistent_hierarchy_working_last_ready_view(
            dst.persistent_hierarchy_working).publication_serial;
        if (!defer_hierarchy_dispatch)
            (void)poll_persistent_hierarchy_working_preview(dst, session);
        result.used_gpu = true;
        result.accepted_serial = session.persistent_hierarchy_latest_accepted_sample_serial;
        result.hierarchy_serial = session.persistent_hierarchy_update_serial;
        result.queued_serial = session.persistent_hierarchy_latest_queued_serial;
        result.ready_serial = session.persistent_hierarchy_latest_ready_serial;
        result.rendered_serial = session.persistent_hierarchy_latest_rendered_serial;
        result.capacity_issue_flags = session.persistent_hierarchy_capacity_issue_flags;
        result.hierarchy_state = session.persistent_hierarchy_last_state;
        result.hierarchy_failure_reason = session.persistent_hierarchy_failure_reason;
        result.sample_accepted = !session.persistent_hierarchy_working_failed &&
            !session.persistent_hierarchy_capacity_blocked;
        result.sample_reused = result.sample_accepted;
        result.preview_updated = result.ready_serial > previous_ready ||
            gpu_paint_persistent_hierarchy_working_last_ready_view(
                dst.persistent_hierarchy_working).publication_serial != previous_publication;
        result.redraw_requested = result.preview_updated;
        if (resolved_candidate_chunks) resolved_candidate_chunks->clear();
        if (result.sample_reused) {
            ++session.height_reused_sample_count;
            gpu_paint_i1_height_builder_reuse(session, sample);
            const uint64_t count = session.height_reused_sample_count;
            if (count == 1u || (count & (count - 1u)) == 0u)
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_height_input_reuse stroke_id=" << session.stroke_id
                        << " accepted_serial=" << result.accepted_serial
                        << " reused_samples=" << count
                        << " policy=exact_frozen_height_predicate new_wire_records=0";
                });
        }
        return result;
    }
    const uint64_t proposed_accepted_serial =
        session.persistent_hierarchy_latest_accepted_sample_serial + 1u;
    result.accepted_serial = proposed_accepted_serial;

    // In Authority mode, "accepted" means that this sample owns an immutable
    // segment in the host working wire.  It must not be published before the
    // segment builder and wire append succeed: doing so advances the commit
    // serial past the last reproducible hierarchy update and later forces the
    // exact commit gate onto the legacy CPU fallback.  The lambda performs the
    // pre-existing bookkeeping only after that durable acceptance point and
    // does not traverse hierarchy cells. Height also retains a small display-only
    // interval union so rendering need not wait for every exact batch.
    auto record_accepted_sample = [&]() {
        if (session.cpu_replay_samples.empty()) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_stroke_intent"
                    << " stroke_id=" << session.stroke_id
                    << " mesh_idx=" << session.mesh_idx
                    << " operation=" << (sample.state_value == 0u ? "erase" : "paint")
                    << " target_state=" << sample.state_value
                    << " material_state_max=" << kSurfacePaintMaterialCount
                    << " material_range_policy=application_filament_limit_v1"
                    << " height_range=" << int(sample.cursor_type == TriangleSelector::HEIGHT_RANGE)
                    << " overhang_angle=" << sample.overhang_angle
                    << " target_locked_until_up=1";
            });
        }
        session.cpu_replay_samples.emplace_back(sample);
        if (hierarchy_authority && session.working_operation == GpuPaintWorkingOperation::HeightRange &&
            sample.cursor_type == TriangleSelector::HEIGHT_RANGE) {
            const Vec3d z_row = session.transform_metric.local_to_world_linear.row(2).transpose();
            if (gpu_paint_append_height_range_preview(session.height_range_preview,
                    z_row.dot(sample.p0.cast<double>()), sample.radius, sample.state_value)) {
                session.height_range_preview.stroke_id = session.stroke_id;
                session.height_range_preview.z_row = z_row.cast<float>();
            }
        }
        session.replay_input_hash =
            gpu_paint_stroke_input_hash(session.cpu_replay_samples);
        session.preview_dirty = true;
        session.last_fallback_reason = GpuPaintPreviewFallbackReason::None;
        ++session.last_counters.sample_count;
        ++dst.dispatch_count;
        result.sample_accepted = true;
        result.redraw_requested = true;
        session.persistent_hierarchy_latest_accepted_sample_serial =
            proposed_accepted_serial;
    };

    append_persistent_hierarchy_working_segment(
        dst, session, sample, result,
        hierarchy_authority && defer_hierarchy_dispatch);

    if (hierarchy_authority) {
        if (result.hierarchy_accepted)
            record_accepted_sample();
        else
            result.accepted_serial =
                session.persistent_hierarchy_latest_accepted_sample_serial;

        // Exact Authority state and commit come exclusively from the working
        // Page archive. The transient height color above is display-only. Keep every
        // legacy and Shadow diagnostic dispatch out of the drag hot path.
        if (resolved_candidate_chunks != nullptr)
            resolved_candidate_chunks->clear();

        result.used_gpu = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_sample_state"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " accepted_serial=" << result.accepted_serial
                << " hierarchy_serial=" << result.hierarchy_serial
                << " queued_serial=" << result.queued_serial
                << " ready_serial=" << result.ready_serial
                << " rendered_serial=" << result.rendered_serial
                << " sample_accepted="
                << PaintProfiling::bool_flag(result.sample_accepted)
                << " hierarchy_accepted="
                << PaintProfiling::bool_flag(result.hierarchy_accepted)
                << " preview_updated="
                << PaintProfiling::bool_flag(result.preview_updated)
                << " hierarchy_state="
                << gpu_paint_hierarchy_sample_state_name(
                       result.hierarchy_state)
                << " capacity_issue_flags="
                << result.capacity_issue_flags
                << " hierarchy_failure_reason="
                << gpu_paint_hierarchy_failure_reason_name(
                       result.hierarchy_failure_reason);
        });
        return result;
    }

    return result;
}

bool GpuPaintStrokePipeline::end_stroke(GpuPaintStrokeSession& session) const
{
    if (!session.active)
        return false;

    session.active = false;
    return true;
}

void GpuPaintStrokePipeline::mark_preview_state_committed(
    GpuPaintStrokeMeshResources& dst,
    uint64_t                     commit_revision) const
{
    // Called only after the existing synchronous CPU/legacy commit has
    // published its new revision. No GPU buffer is touched here: it merely
    // certifies that the resident preview labels equal that committed revision.
    if (dst.page_native_resources || !is_mesh_ready(dst))
        return;
    dst.preview_copy_required = false;
    dst.preview_matches_committed = true;
    dst.preview_commit_revision = commit_revision;
}

void GpuPaintStrokePipeline::invalidate_preview_working_state(GpuPaintStrokeMeshResources& dst) const
{
    // Cancellation and failed recovery never read or overwrite the buffer here;
    // the next begin_stroke() rebuilds it from CPU committed state on the GL
    // thread. This makes an abandoned half-stroke impossible to reuse.
    dst.preview_matches_committed = false;
    dst.preview_copy_required = true;
    dst.preview_commit_revision = 0u;
}

} // namespace Slic3r::GUI
