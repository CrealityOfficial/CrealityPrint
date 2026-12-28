#ifndef slic3r_GUI_GpuPaintPersistentHierarchyRuntime_hpp_
#define slic3r_GUI_GpuPaintPersistentHierarchyRuntime_hpp_

// Module contract:
// Owns a double-buffered OpenGL residency image for hierarchy rendering. All API
// calls that create, bind, wait on, read, or delete GL objects require the GUI
// render thread and its owning context current. The first mutating call binds a
// runtime to std::this_thread::get_id(); later calls from another thread fail
// without touching GL. There is deliberately no destructor because destruction
// may occur after context teardown: the owner must call release() on its GL
// thread before destroying the runtime.
//
// Candidate upload is globally transactional. Its roots, child blocks, slots,
// and publication header are four hierarchy-owned SSBOs. The header remains
// Staging while all payload bytes are uploaded; a buffer-update barrier precedes
// a validation compute dispatch, a shader-storage barrier precedes the one-thread
// READY publication, and a fence follows. A renderer must check the header state
// before reading any node. A failed or unverified candidate can never replace the
// prior committed buffer set. Physical GL names, slots, generations, fences, and
// publication serials are runtime residency only and never enter Store identity.

#include "PersistentHierarchyImage.hpp"

#include <glad/gl.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <thread>
#include "../Policy/MemoryBudget.hpp"

namespace Slic3r::GUI {
class GpuPaintWorkingPageCache;

inline constexpr uint32_t kGpuPaintPersistentHierarchyGpuHeaderVersion = 2u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyPublishWorkgroupSize = 64u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyPublishRequiredBindings = 4u;
// All three renderer views use GL_R32UI, so fragment lookup indexes explicit
// uint words instead of depending on texture-buffer struct packing.
inline constexpr uint32_t kGpuPaintPersistentHierarchyRootWords = 4u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyNodeWords = 4u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyChildBlockWords = 16u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyPoolSlotWords = 4u;

enum class GpuPaintPersistentHierarchyPublicationState : uint32_t {
    Empty = 0u,
    Staging = 1u,
    Ready = 2u,
    Failed = 3u
};

// Exact std430 header consumed by the publication validator and every future
// hierarchy renderer. 64-bit values are split into little-endian low/high words
// so GLSL 4.30 does not require int64 extensions. The pool fields mirror the
// canonical CPU image; validation counters and publication_state are transient.
// free_base/free_count describe the single contiguous cyclic free range. In a
// layered working publication, free_base is the global start of the mutable
// delta and therefore follows both Phase-0 and the immutable parent capacity;
// it must not be interpreted as an alias for the committed source capacity.
// allocation_cursor is the GPU working allocator's monotonic claim counter, so
// allocation is O(1) per invocation and cannot spuriously fail under
// wavefront contention. A committed image always carries allocation_cursor 0.
struct alignas(16) GpuPaintPersistentHierarchyGpuHeader {
    uint32_t header_version = kGpuPaintPersistentHierarchyGpuHeaderVersion;
    uint32_t image_version = kGpuPaintPersistentHierarchyImageVersion;
    uint32_t sparse_abi_version = kGpuPaintSparseAbiVersion;
    uint32_t root_count = 0u;

    uint32_t page_capacity = 0u;
    uint32_t allocator_epoch_lo = 0u;
    uint32_t allocator_epoch_hi = 0u;
    uint32_t working_revision_lo = 0u;

    uint32_t working_revision_hi = 0u;
    uint32_t logical_hash_lo = 0u;
    uint32_t logical_hash_hi = 0u;
    uint32_t wire_hash_lo = 0u;

    uint32_t wire_hash_hi = 0u;
    uint32_t free_base = kGpuPaintSparseInvalidSlot;
    uint32_t pending_request_count = 0u;
    uint32_t exhausted = 0u;

    uint32_t allocation_count = 0u;
    uint32_t allocation_failure_count = 0u;
    uint32_t publication_state =
        static_cast<uint32_t>(GpuPaintPersistentHierarchyPublicationState::Empty);
    uint32_t validation_error_count = 0u;

    uint32_t validation_ready_page_count = 0u;
    uint32_t free_count = 0u;
    uint32_t allocation_cursor = 0u;
    uint32_t reserved2 = 0u;
};

static_assert(std::is_standard_layout_v<GpuPaintPersistentHierarchyGpuHeader>);
static_assert(std::is_trivially_copyable_v<GpuPaintPersistentHierarchyGpuHeader>);
static_assert(alignof(GpuPaintPersistentHierarchyGpuHeader) == 16u);
static_assert(sizeof(GpuPaintPersistentHierarchyGpuHeader) == 96u);
static_assert(offsetof(GpuPaintPersistentHierarchyGpuHeader, page_capacity) == 16u);
static_assert(offsetof(GpuPaintPersistentHierarchyGpuHeader, wire_hash_hi) == 48u);
static_assert(offsetof(GpuPaintPersistentHierarchyGpuHeader, free_base) == 52u);
static_assert(offsetof(GpuPaintPersistentHierarchyGpuHeader, publication_state) == 72u);
static_assert(offsetof(GpuPaintPersistentHierarchyGpuHeader, validation_ready_page_count) == 80u);
static_assert(offsetof(GpuPaintPersistentHierarchyGpuHeader, free_count) == 84u);
static_assert(offsetof(GpuPaintPersistentHierarchyGpuHeader, allocation_cursor) == 88u);

struct GpuPaintPersistentHierarchyGlBufferSet {
    GLuint header_ssbo = 0u;
    GLuint root_ssbo = 0u;
    GLuint child_block_ssbo = 0u;
    GLuint pool_slot_ssbo = 0u;
    GLuint root_tbo = 0u;
    GLuint child_block_tbo = 0u;
    GLuint pool_slot_tbo = 0u;
    GLsync publication_fence = nullptr;
    uint32_t root_count = 0u;
    uint32_t page_capacity = 0u;
    uint64_t allocator_epoch = 0u;
    uint64_t working_revision = 0u;
    uint64_t logical_hash = 0u;
    uint64_t wire_hash = 0u;
    uint64_t resident_bytes = 0u;
    uint32_t allocation_count = 0u;
    // Staging policy travels with the GL slot through promotion and reuse.
    bool reserve_replacement = true;
    bool implicit_default_roots = false;
    bool publication_dispatched = false;
    bool publication_verified = false;
};

// Host authority tuple that qualifies exactly one immutable buffer set for
// renderer visibility. It is CPU-only metadata and owns no GL object. The host
// clears it before attempting to stage a newer authoritative revision, so an old
// READY committed/candidate set may remain allocated but cannot render stale
// paint. Mesh/domain revisions protect resource reuse, while commit/epoch and
// logical/wire hashes bind visibility to the exact validated publication.
struct GpuPaintPersistentHierarchyRendererQualification {
    bool     valid = false;
    uint64_t mesh_revision = 0u;
    uint64_t domain_revision = 0u;
    uint64_t commit_revision = 0u;
    uint64_t allocator_epoch = 0u;
    uint64_t logical_hash = 0u;
    uint64_t wire_hash = 0u;
};

struct GpuPaintPersistentHierarchyRuntime {
    uint32_t runtime_version = 1u;
    std::thread::id owner_thread;
    bool owner_thread_bound = false;
    bool committed_valid = false;
    bool candidate_valid = false;
    uint64_t publication_serial = 0u;
    GpuPaintPersistentHierarchyRendererQualification renderer_qualification;
    GpuPaintPersistentHierarchyGlBufferSet committed;
    GpuPaintPersistentHierarchyGlBufferSet candidate;
    // Each ping-pong GL slot owns its own byte-exact CPU mirror. Promotion swaps
    // the mirrors together with the GL sets, so a later incremental upload is
    // always diffed against the image currently stored in the reused staging
    // slot rather than against the most recently published (other-slot) image.
    GpuPaintPersistentHierarchyImage committed_image;
    GpuPaintPersistentHierarchyImage candidate_image;
    bool committed_image_valid = false;
    bool candidate_image_valid = false;
};

// Non-owning renderer/compute view. Consumer shaders must still read the header
// and use whole-mesh Legacy fallback unless publication_state is Ready. The view
// never transfers deletion responsibility and becomes stale after the next
// stage, promote, discard, or release call. Views are resident only after the
// fixed header readback observed READY; render code never receives a Staging
// candidate as a usable texture-buffer hierarchy.
struct GpuPaintPersistentHierarchyGlView {
    // Borrowed until the next working publication. Its immutable host backing
    // makes parent page blocks recoverable after GPU cache eviction.
    GpuPaintWorkingPageCache* cow_parent_page_cache = nullptr;
    GLuint header_ssbo = 0u;
    GLuint root_ssbo = 0u;
    GLuint child_block_ssbo = 0u;
    GLuint pool_slot_ssbo = 0u;
    GLuint root_tbo = 0u;
    GLuint child_block_tbo = 0u;
    GLuint pool_slot_tbo = 0u;
    // Optional live-stroke Copy-on-Write layer. The ordinary root/child/slot
    // buffers above remain the immutable committed base. cow_override_tbo
    // packs the root directory, compact root records and compact COW pages;
    // renderer and compute consumers resolve it before the base image.
    GLuint cow_override_ssbo = 0u;
    GLuint cow_override_tbo = 0u;
    // Optional immutable parent layer used by a live READY delta. Both root
    // records and child pages fall through to it when absent locally. This is
    // what makes a touched-root canonical rebase proportional to the changed
    // roots instead of requiring a model-sized root-directory seed copy.
    GLuint cow_parent_override_ssbo = 0u;
    GLuint cow_parent_override_tbo = 0u;
    uint32_t cow_root_override_capacity = 0u;
    uint32_t cow_root_override_count = 0u;
    uint32_t cow_base_page_capacity = 0u;
    uint32_t cow_override_page_capacity = 0u;
    uint32_t cow_override_page_count = 0u;
    uint32_t cow_parent_root_override_capacity = 0u;
    uint32_t cow_parent_root_override_count = 0u;
    uint32_t cow_parent_base_page_capacity = 0u;
    uint32_t cow_parent_override_page_capacity = 0u;
    uint32_t cow_parent_override_page_count = 0u;
    uint32_t root_count = 0u;
    uint32_t page_capacity = 0u;
    uint64_t allocator_epoch = 0u;
    uint64_t working_revision = 0u;
    uint64_t logical_hash = 0u;
    uint64_t wire_hash = 0u;
    uint64_t publication_serial = 0u;
    // resident_bytes describes this exact hierarchy image.  The Phase-0 owner
    // may temporarily retain another committed/candidate image while staging;
    // owner_resident_bytes includes both currently owned GL slots. Shadow-only
    // slots also retain their two-image reserve; Store-derived slots use actual
    // ownership, matching their staging policy. W2 adds its private buffers.
    uint64_t resident_bytes = 0u;
    uint64_t owner_resident_bytes = 0u;
    bool implicit_default_roots = false;
    bool resident = false;
    bool publication_verified = false;
    bool cow_override = false;
};

// Pure overflow-safe admission primitive shared by Phase-0 staging and the W2
// working runtime. already_resident_bytes must include every allocation that
// remains live while allocation_bytes is created; out_peak_bytes is written on
// both success and ordinary over-budget rejection, but remains zero on integer
// overflow. A zero budget never means unlimited allocation.
inline bool gpu_paint_persistent_hierarchy_admit_peak_residency(
    uint64_t already_resident_bytes,
    uint64_t allocation_bytes,
    uint64_t budget_bytes,
    uint64_t& out_peak_bytes)
{
    out_peak_bytes = 0u;
    if (allocation_bytes >
        std::numeric_limits<uint64_t>::max() - already_resident_bytes)
        return false;
    out_peak_bytes = already_resident_bytes + allocation_bytes;
    return budget_bytes != 0u && out_peak_bytes <= budget_bytes;
}

// A committed image contains the cumulative result of many checkpoint windows.
// Its capacity is bounded by real residency and driver limits, independently
// of the legacy sparse allocator's per-window default page count. Reserve an
// equally sized replacement for the legacy A/B policy. Store-backed callers
// can rebuild a derivative and opt out of that hypothetical duplicate; actual
// retained allocations still participate in the same hard peak budget.
inline uint32_t gpu_paint_persistent_hierarchy_page_capacity_limit(
    uint64_t stored_root_count, uint64_t retained_resident_bytes,
    uint64_t budget_bytes, uint64_t max_storage_block_bytes,
    uint64_t max_texture_buffer_texels, bool reserve_replacement = true)
{
    if (stored_root_count == 0u ||
        stored_root_count > std::numeric_limits<uint32_t>::max() ||
        retained_resident_bytes >= budget_bytes)
        return 0u;
    const uint64_t root_bytes =
        stored_root_count * sizeof(GpuPaintPersistentHierarchyRoot);
    if (root_bytes > max_storage_block_bytes ||
        root_bytes / sizeof(uint32_t) > max_texture_buffer_texels)
        return 0u;
    const uint64_t image_budget = reserve_replacement ? std::min(
        budget_bytes / 2u, budget_bytes - retained_resident_bytes) :
        budget_bytes - retained_resident_bytes;
    const uint64_t fixed_bytes =
        sizeof(GpuPaintPersistentHierarchyGpuHeader) + root_bytes;
    if (image_budget <= fixed_bytes)
        return 0u;
    const uint64_t page_bytes =
        sizeof(GpuPaintSparseChildBlock) + sizeof(GpuPaintSparsePoolSlot);
    return static_cast<uint32_t>(std::min({
        (image_budget - fixed_bytes) / page_bytes,
        max_storage_block_bytes / sizeof(GpuPaintSparseChildBlock),
        max_texture_buffer_texels / kGpuPaintPersistentHierarchyChildBlockWords,
        uint64_t(kGpuPaintSparseInvalidSlot) - 1u}));
}

enum class GpuPaintPersistentHierarchyRuntimeStatus : uint8_t {
    Success = 0,
    Pending,
    InvalidArgument,
    WrongThread,
    MissingOpenGl43,
    MissingPublishProgram,
    AdmissionRejected,
    CpuImageInvalid,
    CandidateCreateFailed,
    CandidateUploadFailed,
    PublishDispatchFailed,
    PublicationFenceFailed,
    PublicationRejected,
    HeaderReadbackFailed,
    SampleReadbackFailed,
    NoCandidate,
    CandidateNotVerified,
    StaleCandidate
};

// The inactive A/B slot is reusable only after its last renderer use has
// completed and its allocation still covers the next image. Keep the reason in
// the public report so a slow commit can be distinguished from an intentional
// full upload without adding synchronous GL queries to profiling code.
enum class GpuPaintPersistentHierarchyStagingReuseReason : uint8_t {
    Reused = 0,
    SlotMissing,
    SlotBusy,
    FenceMissing,
    RootCountMismatch,
    CapacityInsufficient,
    FencePending
};

enum class GpuPaintPersistentHierarchyUploadMode : uint8_t {
    NewAllocationFull = 0,
    ReusedAllocationFull,
    ReusedAllocationPartial
};

enum class GpuPaintPersistentHierarchyPartialUploadReason : uint8_t {
    Eligible = 0,
    StagingNotReused,
    CpuMirrorInvalid,
    ImageShapeMismatch,
    DenseChanges
};

// CPU-only decision primitive. The runtime performs the zero-timeout fence
// query separately and feeds the result here; tests can therefore cover every
// reuse rejection without creating a GL context.
inline GpuPaintPersistentHierarchyStagingReuseReason
gpu_paint_persistent_hierarchy_classify_staging_reuse(
    bool slot_present,
    bool slot_busy,
    bool fence_present,
    bool root_count_matches,
    bool capacity_sufficient,
    bool fence_signaled)
{
    if (!slot_present)
        return GpuPaintPersistentHierarchyStagingReuseReason::SlotMissing;
    if (slot_busy)
        return GpuPaintPersistentHierarchyStagingReuseReason::SlotBusy;
    if (!fence_present)
        return GpuPaintPersistentHierarchyStagingReuseReason::FenceMissing;
    if (!root_count_matches)
        return GpuPaintPersistentHierarchyStagingReuseReason::RootCountMismatch;
    if (!capacity_sufficient)
        return GpuPaintPersistentHierarchyStagingReuseReason::CapacityInsufficient;
    if (!fence_signaled)
        return GpuPaintPersistentHierarchyStagingReuseReason::FencePending;
    return GpuPaintPersistentHierarchyStagingReuseReason::Reused;
}

// Capacity floor shared by production policy and CPU-only tests. The extra
// logical page is intentional: it rounds a uniform baseline into the same
// bucket as the first Mixed page, eliminating the deterministic first-stroke
// capacity transition. Zero inputs are rejected with a zero floor.
inline size_t gpu_paint_persistent_hierarchy_stable_capacity_floor(
    size_t minimum_headroom,
    size_t capacity_bucket,
    size_t maximum_pages)
{
    if (capacity_bucket == 0u || maximum_pages == 0u)
        return 0u;
    const size_t seed = minimum_headroom < maximum_pages ?
        minimum_headroom + 1u : maximum_pages;
    const size_t quotient = seed / capacity_bucket +
        (seed % capacity_bucket == 0u ? 0u : 1u);
    if (quotient > maximum_pages / capacity_bucket)
        return maximum_pages;
    return std::min(maximum_pages, quotient * capacity_bucket);
}

const char* gpu_paint_persistent_hierarchy_staging_reuse_reason_name(
    GpuPaintPersistentHierarchyStagingReuseReason reason);
const char* gpu_paint_persistent_hierarchy_upload_mode_name(
    GpuPaintPersistentHierarchyUploadMode mode);
const char* gpu_paint_persistent_hierarchy_partial_upload_reason_name(
    GpuPaintPersistentHierarchyPartialUploadReason reason);

struct GpuPaintPersistentHierarchyStageOptions {
    // Hard live-allocation ceiling for this mesh hierarchy owner. Admission
    // includes committed/submitted sets retained while the replacement is
    // allocated, so it bounds staging peak rather than one candidate image.
    // Standalone callers use a conservative fallback; the GUI supplies the
    // same device-derived snapshot used by prewarm and working admission.
    uint64_t budget_bytes = kGpuPaintMemoryFallbackBudgetBytes;
    bool reserve_replacement = true;
    uint64_t external_resident_bytes = 0u;
};

struct GpuPaintPersistentHierarchyRuntimeReport {
    GpuPaintPersistentHierarchyRuntimeStatus status =
        GpuPaintPersistentHierarchyRuntimeStatus::InvalidArgument;
    GpuPaintPersistentHierarchyImageStatus cpu_image_status =
        GpuPaintPersistentHierarchyImageStatus::InvalidArgument;
    GLenum gl_error = GL_NO_ERROR;
    uint64_t requested_bytes = 0u;
    uint64_t retained_resident_bytes = 0u;
    uint64_t peak_resident_bytes = 0u;
    uint32_t observed_publication_state =
        static_cast<uint32_t>(GpuPaintPersistentHierarchyPublicationState::Empty);
    uint32_t validation_error_count = 0u;
    uint32_t validation_ready_page_count = 0u;
    size_t sample_count = 0u;
    bool previous_committed_preserved = false;
    GpuPaintPersistentHierarchyStagingReuseReason staging_reuse_reason =
        GpuPaintPersistentHierarchyStagingReuseReason::SlotMissing;
    GpuPaintPersistentHierarchyUploadMode upload_mode =
        GpuPaintPersistentHierarchyUploadMode::NewAllocationFull;
    GpuPaintPersistentHierarchyPartialUploadReason partial_upload_reason =
        GpuPaintPersistentHierarchyPartialUploadReason::StagingNotReused;
    uint32_t staging_slot_page_capacity = 0u;
    uint32_t root_run_count = 0u;
    uint32_t child_run_count = 0u;
    uint32_t slot_run_count = 0u;
    uint64_t full_payload_bytes = 0u;
    uint64_t changed_payload_bytes = 0u;
    uint64_t uploaded_payload_bytes = 0u;
    uint64_t standby_preallocation_bytes = 0u;
    uint64_t standby_clone_copy_bytes = 0u;
    bool staging_fence_signaled = false;
    bool staging_slot_reused = false;
    bool standby_preallocation_attempted = false;
    bool standby_preallocated = false;
};

GpuPaintPersistentHierarchyGpuHeader gpu_paint_persistent_hierarchy_make_gpu_header(
    const GpuPaintPersistentHierarchyImage& image,
    GpuPaintPersistentHierarchyPublicationState publication_state);

// Uploads and dispatches validation/publication into a private temporary buffer
// set, then installs it as candidate only after every GL command was accepted.
// It never calls glGetBufferSubData or waits for GPU completion. publish_program
// must be gpu_surface_paint_persistent_hierarchy_publish.cs.
GpuPaintPersistentHierarchyRuntimeStatus gpu_paint_persistent_hierarchy_stage_candidate(
    GpuPaintPersistentHierarchyRuntime& runtime,
    const GpuPaintPersistentHierarchyImage& image,
    GLuint publish_program,
    const GpuPaintPersistentHierarchyStageOptions& options,
    GpuPaintPersistentHierarchyRuntimeReport& out_report);

// Zero-timeout fence poll for an idle/frame boundary. Pending performs no
// readback. Once the fence is signaled, exactly one fixed-size header is read and
// checked; the call does not intentionally stall the drag hot path.
GpuPaintPersistentHierarchyRuntimeStatus gpu_paint_persistent_hierarchy_poll_candidate(
    GpuPaintPersistentHierarchyRuntime& runtime,
    GpuPaintPersistentHierarchyRuntimeReport& out_report);

// Optional diagnostic after publication verification. Reads at most sample_count
// deterministic roots, slots, and child blocks and compares them byte-for-field
// with expected_image. This function is synchronous by design and must be called
// only from an explicit diagnostic/manual Gate, never for each drag sample.
GpuPaintPersistentHierarchyRuntimeStatus gpu_paint_persistent_hierarchy_validate_candidate_samples(
    GpuPaintPersistentHierarchyRuntime& runtime,
    const GpuPaintPersistentHierarchyImage& expected_image,
    size_t sample_count,
    GpuPaintPersistentHierarchyRuntimeReport& out_report);

// Atomically changes only CPU ownership after the candidate header was verified.
// The expected tuple prevents a delayed candidate from replacing newer working
// state. The old committed set becomes the fence-guarded inactive A/B staging
// slot after the ownership swap; a later stage reuses it only when its shape is
// sufficient and every preceding renderer command has completed.
GpuPaintPersistentHierarchyRuntimeStatus gpu_paint_persistent_hierarchy_promote_candidate(
    GpuPaintPersistentHierarchyRuntime& runtime,
    uint64_t expected_allocator_epoch,
    uint64_t expected_working_revision,
    uint64_t expected_logical_hash,
    GpuPaintPersistentHierarchyRuntimeReport& out_report);

GpuPaintPersistentHierarchyGlView gpu_paint_persistent_hierarchy_committed_view(
    const GpuPaintPersistentHierarchyRuntime& runtime);
GpuPaintPersistentHierarchyGlView gpu_paint_persistent_hierarchy_candidate_view(
    const GpuPaintPersistentHierarchyRuntime& runtime);

// These functions mutate only CPU qualification metadata and make no GL call,
// so authority publication/failure paths may fail closed even when deletion is
// deferred to a later render-thread release. Setting qualification succeeds only
// for the exact currently staged candidate tuple. Invalidation never destroys or
// promotes a buffer and immediately makes both candidate/committed views
// non-resident to the renderer.
bool gpu_paint_persistent_hierarchy_set_renderer_qualification(
    GpuPaintPersistentHierarchyRuntime& runtime,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t commit_revision,
    uint64_t allocator_epoch,
    uint64_t logical_hash,
    uint64_t wire_hash);
void gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(
    GpuPaintPersistentHierarchyRuntime& runtime);

bool gpu_paint_persistent_hierarchy_discard_candidate(
    GpuPaintPersistentHierarchyRuntime& runtime);
// The owning GL context has already been destroyed. Forget every GL name and
// fence without issuing GL calls; buffer names are handed to the retirement
// tracker so accounting can converge when the driver releases the old context.
void gpu_paint_persistent_hierarchy_abandon_context(
    GpuPaintPersistentHierarchyRuntime& runtime) noexcept;
bool gpu_paint_persistent_hierarchy_release(
    GpuPaintPersistentHierarchyRuntime& runtime);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintPersistentHierarchyRuntime_hpp_
