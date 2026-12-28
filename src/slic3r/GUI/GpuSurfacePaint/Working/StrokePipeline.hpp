#ifndef slic3r_GUI_GpuPaintStrokePipeline_hpp_
#define slic3r_GUI_GpuPaintStrokePipeline_hpp_

// Module contract:
// Owns the transient GPU preview lifecycle for one interactive stroke. It consumes
// a frozen backend/revision snapshot and committed CPU state, dispatches compute
// stages, and returns dirty deltas or replay metadata to the host. It never owns
// undo, serialization, or final commit authority. Resource and dispatch methods
// require the GUI render thread with the application GL context current.

#include <glad/gl.h>

#include <cstddef>
#include <cmath>
#include "../Geometry/BrushOverhang.hpp"
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

#include "../Geometry/Domain.hpp"
#include "../Authority/CanonicalStoreValue.hpp"
#include "../Operations/HeightRange.hpp"
#include "../Operations/RegionEdit.hpp"
#include "../Operations/PageRegionEditTask.hpp"
#include "../Compatibility/HierarchyCompatibilityBridge.hpp"
#include "../Policy/HierarchyRollout.hpp"
#include "../Policy/PathConfig.hpp"
#include "../Policy/Acceleration.hpp"
#include "AcceptedHeightInput.hpp"
#include "PersistentHierarchySegmentBuilder.hpp"
#include "PersistentHierarchyWorkingRuntime.hpp"
#include "../Geometry/SparseDomain.hpp"
#include "../Geometry/SparseCoverage.hpp"
#include "../Geometry/SparsePipeline.hpp"
#include "../Authority/SparseHierarchyStoreBridge.hpp"
#include "../Compute/ComputeProgram.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintGeometry.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHierarchy.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHierarchyTransaction.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintStrokeCoverage.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTypes.hpp"
#include "libslic3r/TriangleSelector.hpp"

namespace Slic3r {
class TriangleMesh;
class MeshChunkTree;
}

namespace Slic3r::GUI {

struct GpuPaintMeshResources;
class GpuPaintPagedStoreResidency;

inline bool gpu_paint_page_resource_admission_supported(
    bool gl_supported, const GpuPaintMemoryBudget& budget) noexcept
{
    return gl_supported && budget.selected && budget.telemetry.compute_supported &&
        budget.budget_bytes != 0u;
}

// Result of the non-blocking Page-authority renderer hand-off. Ready means the
// exact candidate has been publication-verified and atomically installed in
// the render mesh. Rejected never changes the previously installed residency.
enum class GpuPaintPageResidencyTransitionStatus : uint8_t {
    Rejected = 0,
    Pending,
    Prepared,
    Ready
};

// Product/debug gates sampled before a stroke begins. Changing this object during
// a live stroke must not alter the frozen session path.
struct GpuPaintStrokeConfig {
    bool gpu_stroke_enabled           = false;
    bool gpu_stroke_debug_log         = false;
    bool gpu_stroke_validate_with_cpu = false;
};

enum class GpuPaintStrokeBrushMode : uint8_t {
    Sphere = 0,
    Capsule
};

// Immutable input for one dispatch. p0/p1/dir are mesh-local, while radius is a
// world-space length (full band height for HEIGHT_RANGE; p0 is its lower plane).
// The session's frozen SurfacePaintTransformMetric is the
// only permitted conversion between those coordinate systems. facet_hint and
// seed_cell_id refer to the same mesh/domain revisions frozen in the session.
// Samples are copied into CPU replay storage, so caller ownership ends after the
// dispatch call and replay remains valid until the session is reset.
struct GpuPaintStrokeBrushSample {
    GpuPaintStrokeBrushMode mode        = GpuPaintStrokeBrushMode::Sphere;
    TriangleSelector::CursorType cursor_type = TriangleSelector::CursorType::SPHERE;
    Vec3f                   p0          = Vec3f::Zero();
    Vec3f                   p1          = Vec3f::Zero();
    Vec3f                   dir         = Vec3f::Zero();
    Vec3f                   hit_barycentric = Vec3f::Zero();
    float                   radius      = 0.f;
    int                     facet_hint  = -1;
    int                     seed_cell_id = -1;
    uint32_t                state_value = 0;
    // Frozen mesh-local half-space for this accepted sample and replay.
    TriangleSelector::ClippingPlane clipping;
    float overhang_angle = -1.f;
    std::shared_ptr<const GpuPaintRegionEdit> region;
};

// Valid only within one session's frozen transform and precision contract.
// Height execution consumes this affine centre and radius, not the hit facet
// or camera direction. Exact equality avoids changing a boundary predicate.
inline bool gpu_paint_height_samples_equivalent(
    const GpuPaintStrokeBrushSample& lhs,
    const GpuPaintStrokeBrushSample& rhs,
    const SurfacePaintTransformMetric& metric)
{
    if (lhs.cursor_type != TriangleSelector::HEIGHT_RANGE ||
        rhs.cursor_type != TriangleSelector::HEIGHT_RANGE || lhs.region || rhs.region ||
        lhs.state_value != rhs.state_value || lhs.radius != rhs.radius ||
        !std::isfinite(lhs.radius) || lhs.radius <= 0.f ||
        !lhs.p0.allFinite() || !rhs.p0.allFinite() || !metric.valid ||
        !metric.local_to_world_linear.allFinite())
        return false;
    const Vec3d z_row = metric.local_to_world_linear.row(2).transpose();
    if (z_row.squaredNorm() == 0.) return false;
    const double lhs_centre = z_row.dot(lhs.p0.cast<double>()) + lhs.radius * 0.5;
    const double rhs_centre = z_row.dot(rhs.p0.cast<double>()) + rhs.radius * 0.5;
    return std::isfinite(lhs_centre) && std::isfinite(rhs_centre) &&
        lhs_centre == rhs_centre;
}

// Returns a stable FNV-1a hash of the canonical replay trace. Every semantic
// sample field is serialized explicitly in little-endian byte order; compiler
// padding, vector alignment, and process addresses are deliberately excluded.
// The hash is diagnostic identity for A/B replay only. It does not identify a
// mesh, own sample memory, or authorize a GL dispatch or committed-state write.
inline uint64_t gpu_paint_stroke_input_hash(
    const std::vector<GpuPaintStrokeBrushSample>& samples)
{
    // Serialize the trace field-by-field. This keeps replay identity stable
    // across compilers and avoids hashing the struct's ABI padding.
    uint64_t hash = 1469598103934665603ull;
    const auto append_u32 = [&](uint32_t value) {
        for (unsigned int shift = 0; shift < 32; shift += 8) {
            hash ^= static_cast<uint8_t>((value >> shift) & 0xffu);
            hash *= 1099511628211ull;
        }
    };
    const auto append_float = [&](float value) {
        uint32_t bits = 0;
        static_assert(sizeof(bits) == sizeof(value));
        std::memcpy(&bits, &value, sizeof(bits));
        append_u32(bits);
    };
    const auto append_vec3 = [&](const Vec3f& value) {
        append_float(value.x());
        append_float(value.y());
        append_float(value.z());
    };

    append_u32(static_cast<uint32_t>(samples.size()));
    for (const GpuPaintStrokeBrushSample& sample : samples) {
        append_u32(static_cast<uint32_t>(sample.mode));
        append_u32(static_cast<uint32_t>(sample.cursor_type));
        append_vec3(sample.p0);
        append_vec3(sample.p1);
        append_vec3(sample.dir);
        append_vec3(sample.hit_barycentric);
        append_float(sample.radius);
        append_u32(static_cast<uint32_t>(sample.facet_hint));
        append_u32(static_cast<uint32_t>(sample.seed_cell_id));
        append_u32(sample.state_value);
        if (sample.overhang_angle != -1.f) {
            append_u32(0x4f564852u); // OVHR: preserve old unfiltered hashes.
            append_float(sample.overhang_angle);
        }
        if (sample.clipping.is_active()) {
            append_u32(0x434c4950u); // Frozen CLIP; uncut traces keep their identity.
            append_vec3(sample.clipping.normal);
            append_float(sample.clipping.offset);
        }
        if (sample.region) {
            append_u32(0x52475332u); // RGS2: compact and vector providers share one content digest.
            append_u32(uint32_t(sample.region->cell_count()));
            const uint64_t content = gpu_paint_region_content_hash(*sample.region);
            append_u32(uint32_t(content)); append_u32(uint32_t(content >> 32u));
        }
    }
    return hash;
}

enum class GpuPaintPreviewFallbackReason : uint8_t {
    None = 0,
    PipelineUnavailable,
    SessionInactive,
    MeshNotReady,
    ChunkCullFailed,
    FacetCoverageFailed,
    FacetStateWriteFailed
};

inline const char* gpu_paint_preview_fallback_reason_name(GpuPaintPreviewFallbackReason reason)
{
    switch (reason) {
    case GpuPaintPreviewFallbackReason::None:                return "none";
    case GpuPaintPreviewFallbackReason::PipelineUnavailable: return "pipeline_unavailable";
    case GpuPaintPreviewFallbackReason::SessionInactive:     return "session_inactive";
    case GpuPaintPreviewFallbackReason::MeshNotReady:        return "mesh_not_ready";
    case GpuPaintPreviewFallbackReason::ChunkCullFailed:     return "chunk_cull_failed";
    case GpuPaintPreviewFallbackReason::FacetCoverageFailed: return "facet_coverage_failed";
    case GpuPaintPreviewFallbackReason::FacetStateWriteFailed:
        return "facet_state_write_failed";
    default:
        return "unknown";
    }
}

enum class GpuPaintHierarchySampleState : uint8_t {
    NotRequested = 0,
    SourcePending,
    Queued,
    BusyRetained,
    ReadyPublished,
    ContinuationPending,
    CapacityGrowthPending,
    CapacityBlocked,
    WireRejected,
    Fatal
};

inline const char* gpu_paint_hierarchy_sample_state_name(
    GpuPaintHierarchySampleState state)
{
    switch (state) {
    case GpuPaintHierarchySampleState::NotRequested:          return "not_requested";
    case GpuPaintHierarchySampleState::SourcePending:         return "source_pending";
    case GpuPaintHierarchySampleState::Queued:                return "queued";
    case GpuPaintHierarchySampleState::BusyRetained:          return "busy_retained";
    case GpuPaintHierarchySampleState::ReadyPublished:        return "ready_published";
    case GpuPaintHierarchySampleState::ContinuationPending:   return "continuation_pending";
    case GpuPaintHierarchySampleState::CapacityGrowthPending: return "capacity_growth_pending";
    case GpuPaintHierarchySampleState::CapacityBlocked:       return "capacity_blocked";
    case GpuPaintHierarchySampleState::WireRejected:          return "wire_rejected";
    case GpuPaintHierarchySampleState::Fatal:                 return "fatal";
    }
    return "unknown";
}

enum class GpuPaintHierarchyFailureReason : uint8_t {
    None = 0,
    SourcePending,
    GeometryUnavailable,
    SegmentBuildFailed,
    SegmentLimit,
    RootLimit,
    FrontierLimit,
    WireAdmission,
    WireInvalid,
    ProgramUnavailable,
    RuntimeAdmission,
    RuntimeFrontierCapacity,
    RuntimeCellVisitBudget,
    RuntimeSegmentCellTestBudget,
    RuntimeCowRootCapacity,
    RuntimeCowPageCapacity,
    RuntimeTimeout,
    RuntimeSemanticError,
    RuntimeFailure,
    RuntimeMemoryBudget,
    RuntimeProcessingLimit,
    HeightHistoryLimit
};

inline const char* gpu_paint_hierarchy_failure_reason_name(
    GpuPaintHierarchyFailureReason reason)
{
    switch (reason) {
    case GpuPaintHierarchyFailureReason::None:                         return "none";
    case GpuPaintHierarchyFailureReason::SourcePending:                return "source_pending";
    case GpuPaintHierarchyFailureReason::GeometryUnavailable:          return "geometry_unavailable";
    case GpuPaintHierarchyFailureReason::SegmentBuildFailed:           return "segment_build_failed";
    case GpuPaintHierarchyFailureReason::SegmentLimit:                 return "segment_limit";
    case GpuPaintHierarchyFailureReason::RootLimit:                    return "root_limit";
    case GpuPaintHierarchyFailureReason::FrontierLimit:                return "frontier_limit";
    case GpuPaintHierarchyFailureReason::WireAdmission:                return "wire_admission";
    case GpuPaintHierarchyFailureReason::WireInvalid:                  return "wire_invalid";
    case GpuPaintHierarchyFailureReason::ProgramUnavailable:           return "program_unavailable";
    case GpuPaintHierarchyFailureReason::RuntimeAdmission:             return "runtime_admission";
    case GpuPaintHierarchyFailureReason::RuntimeFrontierCapacity:      return "runtime_frontier_capacity";
    case GpuPaintHierarchyFailureReason::RuntimeCellVisitBudget:       return "runtime_cell_visit_budget";
    case GpuPaintHierarchyFailureReason::RuntimeSegmentCellTestBudget: return "runtime_segment_cell_test_budget";
    case GpuPaintHierarchyFailureReason::RuntimeCowRootCapacity:       return "runtime_cow_root_capacity";
    case GpuPaintHierarchyFailureReason::RuntimeCowPageCapacity:       return "runtime_cow_page_capacity";
    case GpuPaintHierarchyFailureReason::RuntimeTimeout:               return "runtime_timeout";
    case GpuPaintHierarchyFailureReason::RuntimeSemanticError:         return "runtime_semantic_error";
    case GpuPaintHierarchyFailureReason::RuntimeFailure:               return "runtime_failure";
    case GpuPaintHierarchyFailureReason::RuntimeMemoryBudget:          return "runtime_memory_budget";
    case GpuPaintHierarchyFailureReason::RuntimeProcessingLimit:       return "runtime_processing_limit";
    case GpuPaintHierarchyFailureReason::HeightHistoryLimit:           return "height_replay_history_limit";
    }
    return "unknown";
}

// Preserve a confirmed admission cause before the runtime report/session is released.
inline GpuPaintHierarchyFailureReason gpu_paint_hierarchy_runtime_failure_reason(
    GpuPaintPersistentHierarchyWorkingRuntimeStatus status,
    GpuPaintPersistentHierarchyWorkingAdmissionReason admission)
{
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    using Admission = GpuPaintPersistentHierarchyWorkingAdmissionReason;
    using Failure = GpuPaintHierarchyFailureReason;
    switch (status) {
    case Status::SourceNotReady: return Failure::SourcePending;
    case Status::AdmissionRejected:
        switch (admission) {
        case Admission::ScratchBudget:
        case Admission::ResidencyBudget:
        case Admission::HostByteBudget: return Failure::RuntimeMemoryBudget;
        case Admission::CowCapacity:
        case Admission::DeviceLimit:
        case Admission::HostNodeBudget:
        case Admission::PageCachePins: return Failure::RuntimeProcessingLimit;
        case Admission::HeightHistoryLimit: return Failure::HeightHistoryLimit;
        default: return Failure::RuntimeAdmission;
        }
    case Status::MissingProgram: return Failure::ProgramUnavailable;
    case Status::PublicationRejected: return Failure::RuntimeSemanticError;
    case Status::Success:
    case Status::Pending:
    case Status::Paused:
    case Status::Busy:
    case Status::NoCandidate: return Failure::None;
    default: return Failure::RuntimeFailure;
    }
}

// Per-sample outcome. In Authority mode, sample acceptance is coupled to the
// immutable host-wire append (`hierarchy_accepted`), or exact reuse of an
// already accepted height predicate (`sample_reused`). It remains independent
// from asynchronous GPU enqueue and renderer-visible READY publication. This
// lets input advance immediately without ever advancing the commit serial past
// data that the hierarchy can reproduce exactly.
struct GpuPaintStrokeDispatchResult {
    bool                          sample_accepted = false;
    bool                          hierarchy_accepted = false;
    bool                          sample_reused = false;
    bool                          preview_updated = false;
    bool                          redraw_requested = false;
    bool                          used_gpu = false;
    uint64_t                      accepted_serial = 0u;
    uint64_t                      hierarchy_serial = 0u;
    uint64_t                      queued_serial = 0u;
    uint64_t                      ready_serial = 0u;
    uint64_t                      rendered_serial = 0u;
    uint32_t                      capacity_issue_flags = 0u;
    GpuPaintHierarchySampleState  hierarchy_state =
        GpuPaintHierarchySampleState::NotRequested;
    GpuPaintHierarchyFailureReason hierarchy_failure_reason =
        GpuPaintHierarchyFailureReason::None;
    GpuPaintPreviewFallbackReason fallback_reason =
        GpuPaintPreviewFallbackReason::None;

    explicit operator bool() const { return preview_updated; }
};

// Diagnostic counters mirrored from the shader counter buffer plus host-side
// validation totals. Counter order in the shader is a wire contract even though
// this struct is not uploaded verbatim.
struct GpuPaintStrokeCounters {
    uint32_t sample_count               = 0;
    uint32_t gpu_chunk_cull_dispatch_count = 0;
    uint32_t gpu_facet_coverage_dispatch_count = 0;
    uint32_t gpu_facet_state_write_dispatch_count = 0;
    uint32_t candidate_chunk_count      = 0;
    uint32_t gpu_candidate_chunk_count  = 0;
    // CPU-observed and GPU-profile copies of the covered-domain-cell queue
    // length; neither value represents a unique source-facet count.
    uint32_t covered_domain_cell_count     = 0;
    uint32_t gpu_covered_domain_cell_count = 0;
    uint32_t dirty_written_facet_count  = 0;
    uint32_t gpu_dirty_written_facet_count = 0;
    uint32_t dirty_written_cell_count   = 0;
    uint32_t gpu_dirty_written_cell_count = 0;
    uint32_t gpu_readback_facet_count   = 0;
    uint32_t gpu_readback_cell_count    = 0;
    uint32_t gpu_fallback_count         = 0;
    uint32_t gpu_chunk_cull_mismatch_count = 0;
    uint32_t gpu_region_visited_facet_count = 0;
    uint32_t gpu_region_frontier_step_count = 0;
    uint32_t gpu_region_accepted_facet_count = 0;
    uint32_t gpu_coverage_boundary_test_cell_count = 0;
    uint32_t gpu_coverage_boundary_rejected_cell_count = 0;
    uint32_t gpu_coverage_weighted_accepted_cell_count = 0;
    uint32_t gpu_coverage_weighted_rejected_cell_count = 0;
    uint32_t gpu_region_rejected_cell_count = 0;
    uint32_t gpu_region_cross_facet_accepted_count = 0;
    uint32_t gpu_region_cross_facet_rejected_count = 0;
    // Nonzero overflow invalidates the whole GPU delta. Claim conflicts are
    // expected under contention and are diagnostic; they never consume slots.
    uint32_t gpu_dirty_facet_overflow_count = 0;
    uint32_t gpu_dirty_cell_overflow_count = 0;
    uint32_t gpu_dirty_facet_claim_conflict_count = 0;
    uint32_t gpu_dirty_cell_claim_conflict_count = 0;

    void reset()
    {
        sample_count              = 0;
        gpu_chunk_cull_dispatch_count = 0;
        gpu_facet_coverage_dispatch_count = 0;
        gpu_facet_state_write_dispatch_count = 0;
        candidate_chunk_count     = 0;
        gpu_candidate_chunk_count = 0;
        covered_domain_cell_count     = 0;
        gpu_covered_domain_cell_count = 0;
        dirty_written_facet_count = 0;
        gpu_dirty_written_facet_count = 0;
        dirty_written_cell_count  = 0;
        gpu_dirty_written_cell_count = 0;
        gpu_readback_facet_count  = 0;
        gpu_readback_cell_count   = 0;
        gpu_fallback_count        = 0;
        gpu_chunk_cull_mismatch_count = 0;
        gpu_region_visited_facet_count = 0;
        gpu_region_frontier_step_count = 0;
        gpu_region_accepted_facet_count = 0;
        gpu_coverage_boundary_test_cell_count = 0;
        gpu_coverage_boundary_rejected_cell_count = 0;
        gpu_coverage_weighted_accepted_cell_count = 0;
        gpu_coverage_weighted_rejected_cell_count = 0;
        gpu_region_rejected_cell_count = 0;
        gpu_region_cross_facet_accepted_count = 0;
        gpu_region_cross_facet_rejected_count = 0;
        gpu_dirty_facet_overflow_count = 0;
        gpu_dirty_cell_overflow_count = 0;
        gpu_dirty_facet_claim_conflict_count = 0;
        gpu_dirty_cell_claim_conflict_count = 0;
    }
};

// Owns reusable OpenGL buffers for previewing one mesh/domain revision. Static
// mesh buffers may be borrowed from GpuPaintMeshResources when
// owns_static_mesh_buffers=false; release must never delete borrowed names.
// cpu_mesh/cpu_chunk_tree are non-owning and valid until resource rebuild.
struct GpuPaintStrokeMeshResources {
    int                    mesh_idx                  = -1;
    uint64_t               mesh_revision             = 0;
    uint64_t               domain_revision           = 0;
    // Exact, versioned geometry identity computed while Phase-1 resources are
    // rebuilt. Authority admission reuses it instead of rescanning every
    // vertex/index at stroke or render frequency. The volume/revision tuple
    // prevents a cache entry from surviving mesh replacement or reorder.
    bool                   authority_mesh_hash_valid = false;
    uint64_t               authority_mesh_hash       = 0;
    uint64_t               authority_mesh_hash_volume_id = 0;
    uint64_t               authority_mesh_hash_mesh_revision = 0;
    // Shared identity of the exact immutable mesh for which the cached hash,
    // Store and compatibility owner were built. Pointer equality is the O(1)
    // pre-update proof; shared ownership keeps the old value valid across a
    // Model snapshot replacement until history reconciliation completes.
    std::shared_ptr<const TriangleMesh> authority_mesh_identity;
    // Last Model annotation epoch installed into the corresponding selector.
    // The pre-update gate uses it only for Legacy volumes, which have no
    // compatibility PublishedRecord from which to prove O(1) equality.
    uint64_t               model_annotation_timestamp = 0;
    // Proof that the live CPU selector was synchronized for Legacy display.
    // GPU publication can update Model without updating this derived selector.
    bool                   legacy_display_selector_valid = false;
    SurfacePaintRevision   legacy_display_selector_revision;
    uint64_t               legacy_display_annotation_timestamp = 0;
    // A read-only hover may reuse synchronization only for this exact selector,
    // paint content, immutable geometry and Store. Registry admission is still
    // checked on every request; revision alone is insufficient across history.
    const TriangleSelector* legacy_display_selector_address = nullptr;
    uint64_t               legacy_display_selector_content_revision = 0;
    SurfacePaintSparseStructuralIdentity legacy_display_store_identity;
    uint64_t               legacy_display_mesh_hash = 0;
    uint64_t               legacy_display_annotation_token = 0;
    // Annotation identity may change after a committed stroke while geometry
    // remains fixed. Cache it only for the exact CPU commit revision; mutable
    // permits const support/render queries to refresh this CPU-only metadata.
    mutable bool           authority_annotation_token_valid = false;
    mutable uint64_t       authority_annotation_token = 0;
    mutable uint64_t       authority_annotation_token_volume_id = 0;
    mutable uint64_t       authority_annotation_token_commit_revision = 0;
    size_t                 source_facet_count        = 0;
    size_t                 chunk_count               = 0;
    GpuPaintDomainMode     domain_mode               = GpuPaintDomainMode::Disabled;
    size_t                 domain_facet_desc_count   = 0;
    size_t                 domain_page_count         = 0;
    size_t                 domain_cell_count         = 0;
    size_t                 domain_neighbor_count     = 0;
    bool                   initialized               = false;
    // The preview buffer can survive a completed stroke only after its exact
    // GPU result has also become the current CPU/legacy committed revision.
    // Any active write, cancellation, readback failure, or resource rebuild
    // clears this qualification, forcing the next begin_stroke() to upload a
    // complete CPU snapshot instead of exposing an uncommitted working state.
    bool                   preview_copy_required     = true;
    bool                   preview_matches_committed = false;
    uint64_t               preview_commit_revision   = 0;
    bool                   owns_static_mesh_buffers  = true;
    bool                   page_native_resources = false;
    bool                   page_resource_admission_supported = false;
    GpuPaintAccelerationGate page_acceleration_gate;
    const TriangleMesh*    cpu_mesh                  = nullptr;
    const MeshChunkTree*   cpu_chunk_tree            = nullptr;
    // Non-owning Phase-0 record; Phase 1 is always released first.  W2 uses it
    // only to borrow a revision-qualified committed hierarchy source and never
    // releases or mutates Phase-0 geometry/label resources through this link.
    GpuPaintMeshResources* render_mesh_resources     = nullptr;
    // Non-owning sparse view borrowed from Phase 0. Teardown only clears these
    // IDs; it must never delete the owner's SSBO names.
    GpuPaintSparseDomainView sparse_domain;
    GLuint                 chunk_bbox_ssbo           = 0;
    GLuint                 chunk_meta_ssbo           = 0;
    GLuint                 chunk_facet_ids_ssbo      = 0;
    GLuint                 mesh_vertex_ssbo          = 0;
    GLuint                 mesh_facet_index_ssbo     = 0;
    GLuint                 mesh_facet_normal_ssbo    = 0;
    GLuint                 facet_neighbor_ssbo       = 0;
    GLuint                 facet_chunk_id_ssbo       = 0;
    GLuint                 domain_facet_desc_ssbo    = 0;
    GLuint                 domain_page_desc_ssbo     = 0;
    GLuint                 domain_cell_desc_ssbo     = 0;
    GLuint                 domain_neighbor_ssbo      = 0;
    GLuint                 chunk_candidate_epoch_ssbo = 0;
    GLuint                 domain_cell_visit_epoch_ssbo = 0;
    GLuint                 preview_domain_cell_state_buffer = 0;
    GLuint                 preview_domain_cell_state_texture = 0;
    GLuint                 candidate_chunk_ssbo      = 0;
    GLuint                 covered_domain_cell_ssbo  = 0;
    GLuint                 dirty_facet_append_ssbo   = 0;
    GLuint                 dirty_facet_index_ssbo    = 0;
    GLuint                 dirty_domain_cell_append_ssbo = 0;
    GLuint                 dirty_domain_cell_state_ssbo = 0;
    GLuint                 dirty_domain_cell_index_ssbo = 0;
    GLuint                 state_write_indirect_buffer = 0;
    GLuint                 counter_ssbo              = 0;
    bool                   legacy_state_layout_ready = false;
    // Readiness of the optional legacy P3 Shadow allocation, never Page evidence.
    bool                   sparse_lookup_ready       = false;
    // Shared immutable topology serves both live reachability and the detached
    // compatibility prewarm worker without copying O(facet_count) records.
    std::shared_ptr<SurfacePaintFacetTopology> facet_topology;
    // Exact root labels are used only to seed an uninitialized authority Store.
    std::vector<uint32_t>  sparse_lookup_root_states;
    bool                   sparse_lookup_implicit_default_roots = false;
    uint64_t               preview_reset_count       = 0;
    uint64_t               dispatch_count            = 0;
    uint64_t               gpu_chunk_cull_dispatch_count = 0;
    uint64_t               gpu_chunk_cull_match_count    = 0;
    uint64_t               gpu_chunk_cull_mismatch_count = 0;
    uint64_t               gpu_facet_coverage_dispatch_count = 0;
    uint64_t               gpu_facet_state_write_dispatch_count = 0;
    bool                   gpu_chunk_cull_ready      = false;
    bool                   gpu_facet_coverage_ready  = false;
    bool                   gpu_facet_state_write_ready = false;
    uint32_t               next_sample_epoch         = 1;
    // CPU descriptors provide stable keys for explicit compatibility records.
    std::vector<GpuPaintDomainFacetDesc> domain_facet_descs;
    std::vector<uint32_t>  domain_cell_facet_ids;
    // Exact initial hierarchy, used until a canonical Store has been published.
    SurfacePaintSparseHierarchy authority_baseline;
    bool                   authority_baseline_initialized = false;
    uint64_t               authority_baseline_mesh_revision = 0u;
    uint64_t               authority_baseline_domain_revision = 0u;
    uint64_t               authority_baseline_commit_revision = 0u;
    uint64_t               authority_baseline_logical_hash = 0u;
    // P4H-W3 logical authority candidate owner. It persists by mesh revision
    // alongside the exact initial baseline, but contains no GL page identity.
    GpuPaintSparseHierarchyStoreOwner sparse_hierarchy_store;
    GpuPaintPageStoreProjectionWitness sparse_hierarchy_page_projection_witness;
    // P4H-W4 owner-thread adapter state. It is populated only at the Authority
    // stage after structural Store publication and retains only canonical CPU
    // compatibility identities/data. Save and slice must acquire their token
    // from this owner; GPU residency slots/generations never enter it.
    GpuPaintHierarchyCompatibilityOwner hierarchy_compatibility;
    GpuPaintHierarchyCompatibilityPrewarmTask hierarchy_compatibility_prewarm;
    // Exact compatibility materialization for the newest committed Store
    // revision. Unlike topology prewarm this task is revision-specific. A new
    // commit replaces the handle without waiting, so obsolete long-running
    // workers can never publish over a newer authority value.
    GpuPaintHierarchyCompatibilityMaterializationTask
        hierarchy_compatibility_materialization;
    // History uses a separate exact producer so the ordinary render heartbeat
    // cannot cancel or consume its result while an Undo/Redo reconciliation is
    // pending. The tiny scalar cursor identifies which O(1)-probed structural
    // value (current/undo/redo) is in flight; the worker still owns all large
    // immutable inputs and shares the normal per-volume single-producer lane.
    GpuPaintHierarchyCompatibilityMaterializationTask
        hierarchy_compatibility_history_materialization;
    std::unique_ptr<GpuPaintSparseHierarchyStoreOwner>
        hierarchy_compatibility_history_store;
    uint64_t hierarchy_compatibility_history_annotation_timestamp = 0u;
    uint64_t hierarchy_compatibility_history_annotation_token = 0u;
    uint8_t  hierarchy_compatibility_history_next_position = 0u;
    uint8_t  hierarchy_compatibility_history_inflight_position =
        std::numeric_limits<uint8_t>::max();
    // One exact accounting miss may restart this same history projection with
    // the worker lane's learned high-water budget. Keeping the bit beside the
    // request identity prevents a persistent allocation/quota failure from
    // becoming an unbounded retry loop.
    bool hierarchy_compatibility_history_budget_retry_used = false;
    // Read-only handle to an older detached producer that survived a Phase-1
    // resource rebuild. It carries no Store or candidate and never waits; the
    // frame coordinator polls it until the keyed lane is idle, then performs
    // exactly one restore retry instead of rebuilding on every frame.
    GpuPaintHierarchyCompatibilityLaneTicket
        hierarchy_compatibility_lane_wait;
    // Set only after a topology prewarm is installed for a restored Store.
    // The idle render heartbeat consumes it once to launch exact projection;
    // active dragging/finalization merely preserves the bit, so compatibility
    // CPU work never competes with the latency-sensitive stroke path.
    bool hierarchy_compatibility_exact_autostart_pending = false;
    // Private, fully validated compatibility value waiting for GUI publication.
    // A detached task prepares it from immutable inputs; only the owner thread
    // may install it here, and update_model_object() may publish it into the
    // ModelVolume annotation after Plater::TakeSnapshot exists. A null pointer
    // while the owner reports
    // PublicationRequired means exact compatibility was deliberately deferred;
    // it is not permission to treat the old annotation as authoritative. The
    // pointer owns no Model or GL reference.
    // A failed automatic publication retains the expensive immutable candidate
    // for an explicit save/Legacy retry, but suppresses render-heartbeat retries
    // that would otherwise loop forever on a deterministic registry conflict.
    bool hierarchy_compatibility_auto_publish_suppressed = false;
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate>
        hierarchy_compatibility_pending;
    // Keep the final, publication-verified working COW image alive across the
    // Authority boundary. In direct mode it is the committed renderer owner and
    // the next stroke's immutable baseline; in fallback mode it bridges frames
    // until an asynchronously staged flat Phase-0 tuple has rendered once.
    bool                   persistent_hierarchy_commit_handoff_pending = false;
    // Direct promotion keeps the final READY+COW owner as the committed
    // renderer generation. False retains the older transient handoff semantics
    // used while an independently staged flat Phase-0 candidate is pending.
    bool                   persistent_hierarchy_commit_handoff_direct = false;
    uint64_t               persistent_hierarchy_commit_handoff_revision = 0u;
    uint64_t               persistent_hierarchy_commit_handoff_logical_hash = 0u;
    SurfacePaintSparseStructuralIdentity
        persistent_hierarchy_commit_handoff_structural_identity;
    uint64_t               persistent_hierarchy_commit_handoff_working_revision = 0u;
    // P4H-W2 per-stroke physical working owner.  It borrows the exact Phase-0
    // committed hierarchy only between begin/end and owns both private working
    // images plus compute scratch.  It never enters Store/history identity and
    // must be explicitly released on the GUI GL thread before Phase-0 buffers.
    mutable GpuPaintPersistentHierarchyWorkingRuntime persistent_hierarchy_working;
    // Shared by display staging and prewarm. Refreshed at stroke boundaries,
    // then copied into the session so Pending/queued work cannot change policy.
    mutable GpuPaintMemoryBudget persistent_hierarchy_memory_budget;
    // Transform-bound CPU preprocessing cache. This stores only source-facet
    // world normals; it never enumerates or chooses a micro-cell. Reachability
    // scratch is mesh-owned so successive samples reuse visit epochs and BFS
    // frontier capacity without clearing source_facet_count entries.
    GpuPaintPersistentHierarchySegmentGeometry persistent_hierarchy_segment_geometry;
    PaintFacetReachabilityScratch persistent_hierarchy_reachability_scratch;
};

// CPU-owned observation accumulated for one frozen stroke. Values describe the
// worst sampled source facet in world units; reference_hash folds deterministic
// relation/coverage results across samples. The record has no GL objects, atomic
// protocol, or commit authority, and resetting it cannot alter preview or paint.
struct GpuPaintStrokeSession {
    bool                                active        = false;
    int                                 mesh_idx      = -1;
    uint64_t                            stroke_id     = 0;
    // These values form the immutable execution snapshot for one stroke. They
    // must only be assigned by begin_stroke() and never re-resolved per sample.
    GpuPaintResolvedPath                resolved_path;
    GpuPaintWorkingOperation            working_operation = GpuPaintWorkingOperation::Brush;
    uint64_t                            mesh_revision = 0;
    uint64_t                            domain_revision = 0;
    uint64_t                            base_commit_revision = 0;
    // Exact immutable Page authority observed before this stroke started.
    // Keeping the tuple in the session makes rollback/failure admission
    // independent of the mutable CPU Store, which may intentionally lag a
    // qualified Page-native commit. The shared owners are released with the
    // session; no Page payload is copied here.
    GpuPaintCanonicalPageBaseline       authority_page_baseline;
    // Live sibling Page displays and private candidates in one height gesture.
    uint64_t                           sibling_resident_bytes = 0u;
    // Frozen at begin_stroke() and uploaded with every coverage dispatch. This
    // CPU-owned snapshot has no GL lifetime and must not be recomputed per sample;
    // doing so would make one stroke observe multiple instance transforms.
    SurfacePaintTransformMetric         transform_metric;
    // Frozen with the path so both CPU and GPU lookup use the same bounded
    // max_lod for every sample in this stroke.
    PaintPrecisionContract              precision_contract;
    GpuPaintHeightRangePreview           height_range_preview;
    // A skipped point is a UI diagnostic, never an accepted sample or undo entry.
    std::optional<Vec3f>                 skipped_circle_position;
    bool                                preview_dirty = false;
    GpuPaintPreviewFallbackReason       last_fallback_reason = GpuPaintPreviewFallbackReason::None;
    GpuPaintStrokeCounters              last_counters;
    struct AuthorityBaselineStatus {
        bool enabled = false;
        bool baseline_ready = false;
        bool baseline_reused = false;
        bool published = false;
        uint32_t unavailable_count = 0u;
        uint32_t budget_rejected_count = 0u;
        size_t explicit_nodes_before = 0u;
        uint64_t logical_hash_before = 0u;
        void reset() { *this = AuthorityBaselineStatus {}; }
    } authority_baseline_status;
    // Immutable CPU projection lease remains stable while preparing Page input.
    std::shared_ptr<const SurfacePaintSparseHierarchy>
        authority_baseline_shared;
    // Hash of the ordered semantic inputs appended by dispatch_brush_sample().
    // Exact reuse of the previous height predicate appends no replay sample.
    // It is recomputed from the CPU-owned replay vector so a caller can compare
    // queued and executing inputs without trusting wall-clock or mouse events.
    uint64_t                            replay_input_hash = 0;
    float overhang_angle = -1.f;
    std::vector<GpuPaintStrokeBrushSample> cpu_replay_samples;
    uint64_t height_reused_sample_count = 0u;
    uint64_t height_startup_page_work = 0u;
    bool height_startup_page_work_valid = false;
    // Sorted source-facet admissions from the same roots used by the working tree.
    std::vector<std::vector<uint32_t>> brush_preview_reachable_facets;
    // P4H-W2 segment contracts for the active sliding suffix. Execution
    // payload lives in the wire; height roots remain here only for wire dumps.
    // Publication-verified rolling checkpoints materialize completed prefixes
    // into the Page archive, then compact these vectors. The frozen predecessor
    // and immutable terminal Page receipt retain the full stroke transaction.
    GpuPaintMemoryBudget persistent_hierarchy_memory_budget;
    bool persistent_hierarchy_working_requested = false;
    bool persistent_hierarchy_working_active = false;
    bool persistent_hierarchy_working_failed = false;
    bool persistent_hierarchy_capacity_blocked = false;
    bool persistent_hierarchy_latest_wire_pending = false;
    uint64_t persistent_hierarchy_latest_accepted_sample_serial = 0u;
    uint64_t persistent_hierarchy_update_serial = 0u;
    uint64_t persistent_hierarchy_latest_queued_serial = 0u;
    uint64_t persistent_hierarchy_latest_ready_serial = 0u;
    bool persistent_hierarchy_region_streaming = false;
    // Exact Fill members can edit the immutable Page archive without replaying
    // leaf cells through GPU windows. This is private preparation, not authority.
    std::unique_ptr<GpuPaintPageRegionEditJob> page_region_edit;
    bool page_region_edit_logged = false;
    uint64_t persistent_hierarchy_latest_rendered_serial = 0u;
    uint64_t persistent_hierarchy_latest_commit_qualified_serial = 0u;
    uint64_t persistent_hierarchy_compacted_segment_count = 0u;
    uint32_t persistent_hierarchy_wire_compaction_count = 0u;
    uint32_t persistent_hierarchy_capacity_issue_flags = 0u;
    GpuPaintHierarchySampleState persistent_hierarchy_last_state =
        GpuPaintHierarchySampleState::NotRequested;
    GpuPaintHierarchyFailureReason persistent_hierarchy_failure_reason =
        GpuPaintHierarchyFailureReason::None;
    // A failed HierarchyAuthority preview that started from an already
    // published canonical Store is fail-closed. The brush bridge keeps the
    // session alive until LeftUp so the current speculative stroke can be
    // rolled back without exposing the generic TriangleSelector fallback.
    // This latch is diagnostic only and prevents one log line per mouse event
    // after the first terminal failure; it grants no commit authority.
    bool persistent_hierarchy_authority_fallback_suppressed = false;
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>
        persistent_hierarchy_working_segments;
    // Retained across a delayed source/worker begin after physical LeftUp.
    bool persistent_hierarchy_height_input_frozen = false;
    // Physical LeftUp/queued end requests a seal of the final accepted Brush
    // wire. Runtime grants private continuation only after exact registration.
    bool persistent_hierarchy_brush_input_frozen = false;
    // GPU execution requires an exact frozen Page baseline. Once admitted, the
    // Page path is sticky for this stroke: a later owner/circuit change must
    // fail closed without replaying already accepted GPU input on the CPU.
    bool persistent_hierarchy_page_native_fast_path = false;
    bool persistent_hierarchy_terminal_archive_ready = false;
    bool persistent_hierarchy_terminal_page_authority_ready = false;
    bool persistent_hierarchy_terminal_page_no_change = false;
    bool persistent_hierarchy_terminal_page_failed = false;
    GpuPaintPersistentHierarchyWorkingWire persistent_hierarchy_latest_working_wire;
    std::shared_ptr<const GpuPaintPersistentHierarchyWorkingWire> persistent_hierarchy_frozen_brush_wire;

    const GpuPaintPersistentHierarchyWorkingWire& persistent_hierarchy_working_wire() const noexcept
    {
        return persistent_hierarchy_frozen_brush_wire ? *persistent_hierarchy_frozen_brush_wire :
            persistent_hierarchy_latest_working_wire;
    }

    bool freeze_brush_input(GpuPaintPersistentHierarchyWorkingRuntime& runtime)
    {
        if (persistent_hierarchy_frozen_brush_wire)
            return gpu_paint_persistent_hierarchy_working_freeze_brush_input(
                runtime, *persistent_hierarchy_frozen_brush_wire);
        return gpu_paint_persistent_hierarchy_working_freeze_brush_input(
            runtime, persistent_hierarchy_latest_working_wire, persistent_hierarchy_frozen_brush_wire);
    }

    GpuPaintPersistentHierarchyWorkingWireAppendState
        persistent_hierarchy_working_wire_append_state;
    bool persistent_hierarchy_finalize_flatten_attempted = false;
    bool persistent_hierarchy_finalize_flatten_in_flight = false;



    void reset()
    {
        gpu_paint_i1_finish(*this); // existing count/hash exported before original reset; no new journal
        active = false;
        mesh_idx = -1;
        stroke_id = 0;
        resolved_path = GpuPaintResolvedPath {};
        working_operation = GpuPaintWorkingOperation::Brush;
        height_range_preview = {};
        mesh_revision = 0;
        domain_revision = 0;
        base_commit_revision = 0;
        authority_page_baseline = {};
        sibling_resident_bytes = 0u;
        transform_metric = SurfacePaintTransformMetric {};
        precision_contract = PaintPrecisionContract {};
        preview_dirty = false;
        last_fallback_reason = GpuPaintPreviewFallbackReason::None;
        last_counters.reset();
        authority_baseline_status.reset();
        authority_baseline_shared.reset();
        replay_input_hash = 0;
        overhang_angle = -1.f;
        cpu_replay_samples.clear();
        height_reused_sample_count = 0u;
        height_startup_page_work = 0u;
        height_startup_page_work_valid = false;
        brush_preview_reachable_facets.clear();
        persistent_hierarchy_memory_budget = {};
        persistent_hierarchy_working_requested = false;
        persistent_hierarchy_working_active = false;
        persistent_hierarchy_working_failed = false;
        persistent_hierarchy_capacity_blocked = false;
        persistent_hierarchy_latest_wire_pending = false;
        persistent_hierarchy_latest_accepted_sample_serial = 0u;
        persistent_hierarchy_update_serial = 0u;
        persistent_hierarchy_latest_queued_serial = 0u;
        persistent_hierarchy_latest_ready_serial = 0u;
        persistent_hierarchy_region_streaming = false;
        page_region_edit.reset();
        page_region_edit_logged = false;
        persistent_hierarchy_latest_rendered_serial = 0u;
        persistent_hierarchy_latest_commit_qualified_serial = 0u;
        persistent_hierarchy_compacted_segment_count = 0u;
        persistent_hierarchy_wire_compaction_count = 0u;
        persistent_hierarchy_capacity_issue_flags = 0u;
        persistent_hierarchy_last_state =
            GpuPaintHierarchySampleState::NotRequested;
        skipped_circle_position.reset();
        persistent_hierarchy_failure_reason =
            GpuPaintHierarchyFailureReason::None;
        persistent_hierarchy_authority_fallback_suppressed = false;
        persistent_hierarchy_working_segments.clear();
        persistent_hierarchy_height_input_frozen = false;
        persistent_hierarchy_brush_input_frozen = false;
        persistent_hierarchy_frozen_brush_wire.reset();
        persistent_hierarchy_page_native_fast_path = false;
        persistent_hierarchy_terminal_archive_ready = false;
        persistent_hierarchy_terminal_page_authority_ready = false;
        persistent_hierarchy_terminal_page_no_change = false;
        persistent_hierarchy_terminal_page_failed = false;
        persistent_hierarchy_latest_working_wire =
            GpuPaintPersistentHierarchyWorkingWire {};
        persistent_hierarchy_working_wire_append_state.reset();
        persistent_hierarchy_finalize_flatten_attempted = false;
        persistent_hierarchy_finalize_flatten_in_flight = false;


    }
};

inline bool gpu_paint_working_operation_page_authority_enabled(
    GpuPaintWorkingOperation operation) noexcept
{
    const auto stage = gpu_paint_requested_page_authority_rollout_stage();
    return (operation == GpuPaintWorkingOperation::HeightRange &&
               gpu_paint_height_range_page_authority_enabled(stage)) ||
        (operation == GpuPaintWorkingOperation::Brush &&
               gpu_paint_brush_page_authority_enabled(stage)) ||
        (operation == GpuPaintWorkingOperation::RegionCells &&
               gpu_paint_region_cells_page_authority_enabled(stage));
}

inline GpuPaintCanonicalPageAuthorityOperation
gpu_paint_canonical_page_authority_operation(
    GpuPaintWorkingOperation operation) noexcept
{
    return operation == GpuPaintWorkingOperation::HeightRange ?
        GpuPaintCanonicalPageAuthorityOperation::HeightRange :
        (operation == GpuPaintWorkingOperation::Brush ?
            GpuPaintCanonicalPageAuthorityOperation::Brush :
            (operation == GpuPaintWorkingOperation::RegionCells ?
                GpuPaintCanonicalPageAuthorityOperation::RegionCells :
                GpuPaintCanonicalPageAuthorityOperation::ShadowOnly));
}

// One immutable predicate is shared by drag failure suppression and commit
// rollback. Page-native strokes prove their predecessor from the baseline
// frozen at begin_stroke(); legacy strokes retain the existing Store proof.
inline bool gpu_paint_session_started_from_published_hierarchy_authority(
    const GpuPaintStrokeMeshResources* resources,
    const GpuPaintStrokeSession& session) noexcept
{
    if (resources == nullptr || !session.active)
        return false;

    const GpuPaintCanonicalPageBaseline& page =
        session.authority_page_baseline;
    const bool trusted_page_predecessor = page.valid() &&
        (page.page_authority || page.cpu_store_fallback_available ||
         page.receipt == nullptr);
    if (gpu_paint_working_operation_page_authority_enabled(
            session.working_operation) &&
        trusted_page_predecessor &&
        page.root_count == resources->source_facet_count &&
        page.semantic_identity.root_count == resources->source_facet_count &&
        page.revision.mesh_revision == session.mesh_revision &&
        page.revision.domain_revision == session.domain_revision &&
        page.revision.commit_revision == session.base_commit_revision)
        return true;

    if (!resources->sparse_hierarchy_store.initialized)
        return false;
    const SurfacePaintRevision& revision =
        resources->sparse_hierarchy_store.store.revision();
    return resources->sparse_hierarchy_store.facet_count ==
               resources->source_facet_count &&
           revision.mesh_revision == session.mesh_revision &&
           revision.domain_revision == session.domain_revision &&
           revision.commit_revision == session.base_commit_revision;
}

// GPU admission and commit must select the same Page backend. Immutable
// Page receipts carry the exact revision and publication proof.
inline bool gpu_paint_uses_working_commit_evidence(const GpuPaintResolvedPath& path)
{
    return gpu_paint_path_uses_page_authority(path);
}

// Pure decision used by the GUI Finalizing state. Pending means another
// zero-timeout render-frame step is required; Ready guarantees that the view
// is the exact final stroke revision; TerminalFailure routes immediately to
// the existing failure/fallback publication without repeating the same drain.
enum class GpuPaintHierarchyFinalizationProgress : uint8_t {
    Pending = 0,
    Ready,
    TerminalFailure
};

inline GpuPaintHierarchyFinalizationProgress
gpu_paint_hierarchy_finalization_progress(
    const GpuPaintStrokeSession& session,
    const GpuPaintPersistentHierarchyGlView& working_view,
    uint64_t expected_serial)
{
    // Authority acceptance is the durable host-wire contract.  Once input has
    // stopped, a mismatch between that contract and the hierarchy serial cannot
    // be repaired by waiting for more GPU work: committing either side would
    // silently drop or invent a brush sample.  Treat only that invariant breach
    // (plus explicitly latched failures) as terminal; ordinary admission
    // pressure remains Pending and is drained over subsequent render frames.
    if (session.persistent_hierarchy_working_failed ||
        session.persistent_hierarchy_capacity_blocked ||
        session.persistent_hierarchy_terminal_page_failed ||
        session.persistent_hierarchy_latest_accepted_sample_serial !=
            session.persistent_hierarchy_update_serial)
        return GpuPaintHierarchyFinalizationProgress::TerminalFailure;

    if (session.page_region_edit) {
        if (session.working_operation != GpuPaintWorkingOperation::RegionCells ||
            !session.persistent_hierarchy_page_native_fast_path || expected_serial != 1u ||
            session.persistent_hierarchy_update_serial != expected_serial)
            return GpuPaintHierarchyFinalizationProgress::TerminalFailure;
        const auto* result = session.page_region_edit->result();
        if (!result) return GpuPaintHierarchyFinalizationProgress::Pending;
        return result->status == GpuPaintTerminalPageCandidateStatus::Rejected ?
            GpuPaintHierarchyFinalizationProgress::TerminalFailure :
            GpuPaintHierarchyFinalizationProgress::Ready;
    }

    if (!session.persistent_hierarchy_latest_wire_pending &&
        session.persistent_hierarchy_last_state ==
            GpuPaintHierarchySampleState::ReadyPublished &&
        session.persistent_hierarchy_update_serial == expected_serial &&
        session.persistent_hierarchy_latest_accepted_sample_serial ==
            expected_serial &&
        session.persistent_hierarchy_latest_ready_serial >= expected_serial &&
        working_view.resident && working_view.publication_verified &&
        working_view.working_revision == expected_serial)
        return GpuPaintHierarchyFinalizationProgress::Ready;

    return GpuPaintHierarchyFinalizationProgress::Pending;
}

// Metadata-only source qualification, also used by CPU-only admission tests.
bool gpu_paint_page_borrowed_geometry_matches(
    const GpuPaintStrokeMeshResources& src, const GpuPaintMeshResources& owner) noexcept;

// Coordinates compute programs and transient resources. Shader program objects are
// cached by the pipeline and therefore require destruction on the owning GL thread.
class GpuPaintStrokePipeline {
public:
    // Drops CPU session state only; mesh resources and committed state are untouched.
    void clear_session(GpuPaintStrokeSession& session) const;

    // Releases all GL names owned by dst and clears borrowed references.
    void release_mesh_resources(GpuPaintStrokeMeshResources& dst);

    // Rebuilds reusable preview resources for one mesh revision. Render resources
    // may supply borrowed static buffers/domain records. The mutable owner pointer
    // is retained for resource qualification; this owner never deletes borrowed
    // MeshResources GL names. Failure leaves dst non-ready so the host can
    // select CPU preview.
    void init_mesh_resources(
        GpuPaintStrokeMeshResources& dst,
        int                          mesh_idx,
        const TriangleMesh&          mesh,
        const MeshChunkTree*         chunk_tree,
        uint64_t                     mesh_revision,
        GpuPaintMeshResources*       render_mesh_resources);

    // Preallocates Page COW owners and fixed drag scratch when a Page baseline
    // is available, initializes
    // the GPU history-head default, and prepares transform-bound segment geometry
    // plus reachability epochs without borrowing/publishing hierarchy state.
    // Intended for one selected large mesh while the paint tool is becoming ready.
    bool prewarm_persistent_hierarchy_working(
        GpuPaintStrokeMeshResources& dst,
        const SurfacePaintTransformMetric& transform_metric,
        uint64_t phase0_owner_resident_bytes = 0u) const;

    // Metadata-only readiness query; it does not bind or mutate GL state.
    bool is_mesh_ready(const GpuPaintStrokeMeshResources& src) const;
    bool is_page_mesh_ready(const GpuPaintStrokeMeshResources& src) const;
    bool is_height_range_program_ready() const { return ensure_persistent_hierarchy_working_program(); }

    // Copies committed state into preview buffers and freezes path, revisions, and
    // vectors and the metric are borrowed only for this GUI/GL-thread call.
    bool begin_stroke(
        GpuPaintStrokeMeshResources&       dst,
        GpuPaintStrokeSession&             session,
        const std::vector<uint32_t>&       committed_facet_states,
        const std::vector<uint32_t>&       committed_domain_cell_states,
        uint64_t                           stroke_id,
        const GpuPaintResolvedPath&        resolved_path,
        const SurfacePaintTransformMetric& transform_metric,
        uint64_t                           base_commit_revision,
        GpuPaintWorkingOperation           operation = GpuPaintWorkingOperation::Brush,
        const GpuPaintCanonicalPageBaseline& authority_page_baseline = {},
        uint64_t sibling_resident_bytes = 0u) const;

    // Appends one replay sample to the Page working hierarchy. GPU admission
    // requires HierarchyAuthority; accepted GPU failures retain the published
    // predecessor without mutating authoritative CPU state.
    GpuPaintStrokeDispatchResult dispatch_brush_sample(
        GpuPaintStrokeMeshResources&       dst,
        GpuPaintStrokeSession&             session,
        const GpuPaintStrokeBrushSample&   sample,
        const TriangleSelector::Cursor&    preview_cursor,
        const std::vector<int>*            candidate_chunks = nullptr,
        std::vector<int>*                  resolved_candidate_chunks = nullptr,
        bool                               defer_hierarchy_dispatch = false) const;

    // Marks input complete after the caller has finalized or cancelled the
    // Page transaction. This method does not publish CPU/Model state.
    bool end_stroke(GpuPaintStrokeSession& session) const;

    // P4-W1 working-state continuity controls. These calls only manage the
    // reusable preview-buffer qualification; they neither publish a receipt nor
    // modify CPU/Model state. The caller must mark a revision only after the
    // legacy-compatible synchronous commit has succeeded.
    void mark_preview_state_committed(GpuPaintStrokeMeshResources& dst,
                                      uint64_t                     commit_revision) const;
    void invalidate_preview_working_state(GpuPaintStrokeMeshResources& dst) const;

    // Polls and, when possible, dispatches the newest complete stroke-union
    // wire without waiting. While a newer candidate is pending or rejected,
    // the last publication-verified READY view remains drawable; an empty view
    // means no verified working image has ever been published for this stroke.
    GpuPaintPersistentHierarchyGlView poll_persistent_hierarchy_working_preview(
        GpuPaintStrokeMeshResources& dst,
        GpuPaintStrokeSession& session) const;

    // Backpressure for one logical fill: drain and retire verified wire before
    // admitting another compact member window. It never commits a Page/history.
    GpuPaintHierarchyFinalizationProgress poll_region_execution_window(
        GpuPaintStrokeMeshResources& dst, GpuPaintStrokeSession& session) const;

    // Drains retained samples to exact READY and seals the final Page archive.
    // Source preparation and archive work yield across render frames. The
    // immutable Page receipt remains the only stroke publication evidence.
    bool finalize_persistent_hierarchy_working_pages(
        GpuPaintStrokeMeshResources& dst,
        GpuPaintStrokeSession& session) const;

    // Cancels the private W2 physical owner on the GUI GL thread.  Committed
    // Phase-0 hierarchy, Store, selector, and legacy preview state are untouched.
    void cancel_persistent_hierarchy_working(
        GpuPaintStrokeMeshResources& dst,
        GpuPaintStrokeSession& session) const;

    GpuPaintPersistentHierarchyGlView
    persistent_hierarchy_commit_handoff_view(
        const GpuPaintStrokeMeshResources& dst) const;
    bool persistent_hierarchy_commit_handoff_matches(
        const GpuPaintStrokeMeshResources& dst,
        const GpuPaintPersistentHierarchyGlView& committed_view) const;
    void complete_persistent_hierarchy_commit_handoff(
        GpuPaintStrokeMeshResources& dst) const;

    void invalidate_authority_baseline(
        GpuPaintStrokeMeshResources& dst,
        GpuPaintStrokeSession& session,
        const char* reason) const;

    // Encodes the already-qualified logical hierarchy into an immutable,
    // hierarchy-owned GPU page image and starts asynchronous READY publication.
    // This call requires the GUI GL thread, never waits for the publication
    // fence, and never changes the legacy preview or committed CPU authority.
    // Scene archive-only mode skips a redundant all-node active-root scan.
    // A later render-frame poll either promotes the complete image or keeps the
    // previous committed image and falls back for the whole mesh.
    bool stage_persistent_hierarchy_preview(
        GpuPaintMeshResources&              render_dst,
        const GpuPaintStrokeMeshResources& stroke_src,
        uint64_t                            committed_revision,
        const SurfacePaintHierarchySnapshot* trusted_canonical_snapshot =
            nullptr,
        bool scene_archive_only_roots = false) const noexcept;

    // Stages/polls the renderer derivative for an already-published terminal
    // Page value. pending is caller-owned so the old committed residency and
    // final working READY remain selectable throughout asynchronous staging.
    // The render pointer is replaced only after zero-timeout publication
    // verification and a second exact owner/baseline check. Any rejection or
    // authority change destroys only the private candidate and leaves the old
    // renderer owner untouched. This path never asks for a CPU Store identity,
    // materializes TriangleSelector state, or waits for a GL fence.
    GpuPaintPageResidencyTransitionStatus
    stage_or_poll_page_authority_residency(
        GpuPaintMeshResources& render_dst,
        const GpuPaintStrokeMeshResources& stroke_src,
        const GpuPaintCanonicalPageBaseline& page_baseline,
        const SurfacePaintRevision& target_revision,
        std::shared_ptr<GpuPaintPagedStoreResidency>& pending,
        bool defer_install_until_owner_current = false,
        uint64_t sibling_resident_bytes = 0u) const noexcept;

    // Proves the committed default roots and stages their immutable Page source.
    // Shared by first brush and first Triangle hover/click; does not begin an
    // edit, publish paint or add history. Pending residency is reused/polled by
    // the caller. The existing memory/program/source checks still apply.
    GpuPaintCanonicalPageBaseline prepare_implicit_default_page_source(
        GpuPaintMeshResources& render_dst,
        const GpuPaintStrokeMeshResources& stroke_src,
        const std::vector<uint32_t>& committed_facet_states,
        uint64_t committed_revision, uint64_t stroke_id = 0u) const noexcept;

private:
    bool prepare_authority_baseline(
        GpuPaintStrokeMeshResources& dst,
        GpuPaintStrokeSession& session) const;

    bool ensure_persistent_hierarchy_publish_program() const;
    bool ensure_persistent_hierarchy_working_program() const;
    void begin_persistent_hierarchy_working(
        GpuPaintStrokeMeshResources& dst,
        GpuPaintStrokeSession& session) const;
    void append_persistent_hierarchy_working_segment(
        GpuPaintStrokeMeshResources& dst,
        GpuPaintStrokeSession& session,
        const GpuPaintStrokeBrushSample& sample,
        GpuPaintStrokeDispatchResult& result,
        bool defer_dispatch) const;
private:
    mutable std::unique_ptr<GpuPaintComputeProgram> m_persistent_hierarchy_publish_program;
    mutable std::unique_ptr<GpuPaintComputeProgram> m_persistent_hierarchy_working_program;
    mutable bool                                     m_persistent_hierarchy_publish_program_init_failed = false;
    mutable bool                                     m_persistent_hierarchy_working_program_init_failed = false;
};

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintStrokePipeline_hpp_
