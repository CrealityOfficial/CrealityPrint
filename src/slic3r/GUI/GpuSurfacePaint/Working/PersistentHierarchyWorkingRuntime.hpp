#ifndef slic3r_GUI_GpuPaintPersistentHierarchyWorkingRuntime_hpp_
#define slic3r_GUI_GpuPaintPersistentHierarchyWorkingRuntime_hpp_

// OpenGL owner for one active hierarchy preview stroke.
//
// All calls that touch GL require the GUI render thread and its current context.
// The runtime borrows one immutable, host-verified committed hierarchy view for
// the duration of the stroke. READY and CANDIDATE own only Copy-on-Write sparse
// overrides: one root directory, compact changed roots and compact copied/new
// pages. The committed source remains immutable and is resolved underneath the
// override by both compute and rendering. READY/CANDIDATE deltas may share one
// immutable materialized prefix: root metadata remains complete in each delta,
// while large page payloads stay in the shared base and are addressed
// through a disjoint virtual-page range. A zero-timeout fence poll is the only
// promotion/ownership-transfer boundary.
// No synchronous frontier/page readback occurs on the drag hot path; failure
// destroys only CANDIDATE and leaves READY/committed authority untouched.
//
// This object deliberately has no destructor because GL deletion after context
// teardown is unsafe.  Its stroke-resource owner must call release() before the
// Phase-0 hierarchy view or context is destroyed.  Logical Store authority and
// history never consume this physical runtime.

#include "../Integration/ProgressSchedule.hpp"
#include "../Integration/ProgressWakeup.hpp"
#include "PersistentHierarchyWorking.hpp"
#include "HistoryFacetIndex.hpp"
#include "../Archive/WorkingPageArchive.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"

#include <glad/gl.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <thread>
#include <tuple>
#include <vector>

namespace Slic3r {
class SurfacePaintSparseHierarchy;
class SurfacePaintSparseStructuralSnapshotReceipt;
struct SurfacePaintHierarchySnapshot;
struct SurfacePaintSparseStructuralIdentity;
struct SurfacePaintSparseStructuralTransaction;
}

namespace Slic3r::GUI {

class GpuPaintPagedStoreResidency;
class GpuPaintWorkingPageCache;
class GpuPaintCanonicalPageReceipt;
class GpuPaintCanonicalStoreOwner;
struct GpuPaintPageSemanticIdentityV2;
enum class GpuPaintCanonicalPageAuthorityOperation : uint8_t;

// Private measurement layout; the normal working/wire ABI remains unchanged.
enum class GpuPaintWorkingDiagnosticVariant : uint8_t { None = 0, CopyBirthV1 = 1 };

// Private frontier certificate; the normal 96-byte frontier ABI is unchanged.
inline constexpr uint32_t kGpuPaintPersistentHierarchyHeightSingleton = 1u << 4u;

// Existing scratch fallback; total live residency is also bounded by MemoryBudget.
inline constexpr uint64_t kGpuPaintWorkingScratchDefaultBytes = 256ull * 1024ull * 1024ull;

struct GpuPaintSparseHierarchyStoreOwner;
struct GpuPaintSparseHierarchyStoreCandidate;
struct GpuPaintSparseHierarchyStorePrepareReport;

// Host-side admission diagnostics are kept separate from shader overflow
// flags. In particular, ScratchBudget means the retained exact wire would
// require a growing scratch allocation beyond the configured budget; it is a
// checkpoint/compaction boundary, not a fatal stroke error.
enum class GpuPaintPersistentHierarchyWorkingAdmissionReason : uint8_t {
    None = 0u,
    CowLayout,
    CowCapacity,
    PageEvidenceLayout,
    ScratchLayout,
    ScratchBudget,
    ResidencyBudget,
    DeviceLimit,
    HostNodeBudget,
    HostByteBudget,
    CheckpointAuthority,
    // Planned archive sealing is not a failed capacity/budget admission.
    ArchiveWindow,
    // Bounded working-cache pins, not exhaustion of the global VRAM budget.
    PageCachePins,
    HeightHistoryLimit
};

inline bool gpu_paint_persistent_hierarchy_streaming_pressure_reason(
    GpuPaintPersistentHierarchyWorkingAdmissionReason reason)
{
    return reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::PageCachePins ||
           reason ==
               GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget ||
           reason ==
               GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget;
}

inline const char* gpu_paint_persistent_hierarchy_working_admission_reason_name(
    GpuPaintPersistentHierarchyWorkingAdmissionReason reason)
{
    switch (reason) {
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::None:
        return "none";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::CowLayout:
        return "cow_layout";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::CowCapacity:
        return "cow_capacity";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::PageEvidenceLayout:
        return "page_evidence_layout";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchLayout:
        return "scratch_layout";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget:
        return "scratch_budget";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget:
        return "residency_budget";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::DeviceLimit:
        return "device_limit";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::HostNodeBudget:
        return "host_node_budget";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget:
        return "host_byte_budget";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::CheckpointAuthority:
        return "checkpoint_authority";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::ArchiveWindow:
        return "archive_window";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::PageCachePins:
        return "page_cache_pins";
    case GpuPaintPersistentHierarchyWorkingAdmissionReason::HeightHistoryLimit:
        return "height_replay_history_limit";
    }
    return "unknown";
}

inline bool gpu_paint_archive_join_may_defer_compaction(
    GpuPaintPersistentHierarchyWorkingAdmissionReason request,
    GpuPaintPersistentHierarchyWorkingAdmissionReason ready,
    bool checkpoint_wire_compaction_required)
{
    using Reason = GpuPaintPersistentHierarchyWorkingAdmissionReason;
    const auto ordinary = [](Reason reason) {
        return reason == Reason::None || reason == Reason::ArchiveWindow;
    };
    return !checkpoint_wire_compaction_required && ordinary(request) && ordinary(ready);
}

enum class GpuPaintPersistentHierarchyHistoryPatchTarget : uint32_t {
    FacetHead = 0u,
    NodeNext = 1u
};

// Transient CPU -> GPU scatter record for the additive history index. Random
// head/next updates are accumulated on the host, uploaded once, and applied by
// MODE_APPLY_HISTORY_PATCHES in the persistent hierarchy work shader. This
// record is physical working scratch and never enters Store/history identity.
struct alignas(16) GpuPaintPersistentHierarchyHistoryPatchGpuRecord {
    uint32_t target = 0u;
    uint32_t index = 0u;
    uint32_t value = 0u;
    uint32_t reserved = 0u;
};

static_assert(sizeof(GpuPaintPersistentHierarchyHistoryPatchGpuRecord) == 16u);

// Each owning ping-pong set keeps its Page validation bitmap beside its COW image.
enum class GpuPaintDispatchEvidenceLayout : uint32_t {
    None = 0u,
    PageDirtyBitmap
};

inline const char* gpu_paint_dispatch_evidence_layout_name(GpuPaintDispatchEvidenceLayout layout)
{
    switch (layout) {
    case GpuPaintDispatchEvidenceLayout::None: return "none";
    case GpuPaintDispatchEvidenceLayout::PageDirtyBitmap: return "page_dirty_bitmap";
    }
    return "unknown";
}


struct GpuPaintPersistentHierarchyWorkingGlSet {
    GpuPaintPersistentHierarchyGlBufferSet hierarchy;
    // Packed COW storage layout in uint words:
    //   root_to_override[root_count]
    //   override_root_facet[root_override_capacity]
    //   override_roots[root_override_capacity * 4]
    //   override_pages[override_page_capacity * 20]
    // One page contains one 16-word ChildBlock and one 4-word PoolSlot.
    GLuint cow_override_ssbo = 0u;
    GLuint cow_override_tbo = 0u;
    uint32_t cow_root_override_capacity = 0u;
    uint32_t cow_override_page_capacity = 0u;
    uint32_t cow_root_override_count = 0u;
    uint32_t cow_override_page_count = 0u;
    uint64_t cow_override_bytes = 0u;
    bool cow_initialized = false;
    // True only while the dense root directory still contains the invalid
    // sentinel in every entry. Prewarm uses this to keep the first dispatch
    // from immediately repeating the same multi-megabyte GPU clear.
    bool cow_directory_empty = false;
    // Root dirty bits followed by page dirty bits for incremental validation.
    GLuint dispatch_evidence_ssbo = 0u;
    GpuPaintDispatchEvidenceLayout dispatch_evidence_layout = GpuPaintDispatchEvidenceLayout::None;
    uint32_t dispatch_evidence_word_capacity = 0u;
    bool     dispatch_evidence_empty        = false;
    uint32_t target_state                   = 0u;
    uint32_t applied_segment_count          = 0u;
    // P2 continuation is published only at an exact segment-prefix boundary.
    // requested_segment_count is the newest retained wire while
    // applied_segment_count is the renderer-safe READY prefix owned by this
    // set.  A prefix is never eligible for terminal Page commit.
    uint32_t requested_segment_count  = 0u;
    uint32_t slice_base_segment_count = 0u;
    bool     continuation_pending     = false;
    bool     height_single_root_slice = false;
    // Immutable per-dispatch lookahead, consumed only after GPU validation.
    uint32_t page_cache_next_unit_required_blocks = 0u;
    uint32_t page_cache_pin_limit_blocks = 0u;
    bool page_cache_next_unit_dependency_complete = false;
    uint64_t applied_wire_prefix_hash = 0u;
    // Number of earlier stroke segments already materialized into this set but
    // no longer retained in the sliding host wire.
    uint64_t wire_base_segment_count  = 0u;
    uint64_t seed_update_serial       = 0u;
    GLsync   completion_fence         = nullptr;
    GpuPaintSubmissionTiming submission_timing;
    uint64_t completion_receipt_serial = 0u;
    uint64_t update_serial            = 0u;
    // Identifies the exact timed refinement dispatch that produced this
    // candidate. update_serial is intentionally reused by continuation
    // prefixes and retries, so it is not sufficient for adaptive batching.
    uint64_t adaptive_batch_token     = 0u;
    // Records the policy used by the dispatch currently protected by
    // completion_fence. Checkpoint and WORK-cursor passes deliberately use a
    // full scan even when binding 13 has the Page-native bitmap layout.
    bool     incremental_validation_dispatched = false;
    bool     dispatch_pending         = false;
    bool     publication_verified     = false;
    bool     seeded_from_ready        = false;
    bool     resumed_inactive_ready   = false;
    bool     cloned_ready_seed        = false;
    // P2-B checkpoint candidates contain the same exact segment prefix as the
    // READY source, but only its reachable COW pages.
    bool     cow_checkpoint_candidate = false;
    // A WORK-only budget boundary keeps this partially mutated candidate and
    // the exact unconsumed frontier alive. No hierarchy replay occurs
    // when the next GUI-frame time slice resumes it.
    bool     work_continuation_pending = false;
    bool     continuation_frontier_is_a = true;
    uint32_t continuation_frontier_count = 0u;
    uint32_t continuation_fixed_root_count = 0u;
    uint32_t continuation_max_lod = 0u;
    // 0: linear; 1: indexed full replay; 2: indexed full and incremental.
    uint32_t continuation_history_mode = 0u;
    GpuPaintPersistentHierarchyWorkingAdmissionReason
        checkpoint_admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
    uint32_t cow_checkpoint_source_page_count = 0u;
};

// Five asynchronous GPU timestamps delimit one working update:
// [0,1] history, [1,2] compute, [2,3] validation, [3,4] receipt staging.
// Timestamp queries do not open a GL_TIME_ELAPSED scope, so they cannot nest or
// conflict with the renderer's independent draw timer. Results are consumed
// only after the final timestamp reports available; the GUI thread never waits.
struct GpuPaintPersistentHierarchyWorkingTimerQuery {
    uint64_t completion_receipt_serial = 0u;
    std::array<GLuint, 5> ids {{0u, 0u, 0u, 0u, 0u}};
    // Opt-in asynchronous per-level subdivision; the final receipt timestamp
    // also fences these queries. No synchronous GPU reads on the hot path.
    std::array<GLuint, 65> level_ids {};
    uint32_t measured_levels = 0u;
    bool pending = false;
    bool checkpoint = false;
    uint64_t stroke_id = 0u;
    uint64_t update_serial = 0u;
    uint64_t adaptive_batch_token = 0u;
    uint64_t submitted_at_us = 0u;
    uint32_t history_patch_count = 0u;
    uint32_t hierarchy_level_count = 0u;
    uint32_t initial_frontier_count = 0u;
    uint32_t segment_count = 0u;
    uint32_t slice_segment_count = 0u;
};

struct GpuPaintPersistentHierarchyWorkingRuntime {
    GpuPaintProgressFenceEvidence progress_fences;
    std::thread::id owner_thread;
    bool owner_thread_bound = false;
    bool source_valid = false;
    // Weak, enqueue-only notification: never touches GL or retains the painter.
    GpuPaintProgressWakeup::CompletionNotification archive_worker_notification;
    GpuPaintWorkingDiagnosticVariant diagnostic_variant = GpuPaintWorkingDiagnosticVariant::None;
    bool diagnostic_variant_latched = false;
    GLuint diagnostic_program = 0u;
    // Diagnostics only: never serialized, admitted, or used as an authority epoch.
    uint64_t observation_incarnation = 0u;
    uint64_t stroke_id = 0u;
    uint64_t        base_commit_revision           = 0u;
    // Physical Phase-0 storage may intentionally remain the immutable root of
    // several directly promoted COW generations. Keep its revision separate
    // from base_commit_revision, which advances after every Store commit. This
    // preserves exact borrowed-buffer validation without forcing a full flat
    // hierarchy upload merely to rename the logical committed generation.
    uint64_t        source_commit_revision         = 0u;
    uint64_t        mesh_revision                  = 0u;
    uint64_t        domain_revision                = 0u;
    uint64_t        publication_serial             = 0u;
    uint64_t        source_allocator_epoch         = 0u;
    uint64_t        latest_requested_update_serial = 0u;
    uint64_t        latest_requested_wire_hash     = 0u;
    // Adaptive P2 segment-prefix quantum. WORK continues from an in-GPU cell
    // cursor, FRONTIER first grows bounded scratch, and mixed/legacy pressure
    // may still halve this value before retrying from exact READY.
    uint32_t                                continuation_segment_batch_limit = 0u;
    // Singleton height descriptors have root/work caps independent of the
    // work-partitioned batch quantum, with the same pressure retry protocol.
    uint32_t                                continuation_height_root_limit = 0u;
    // Frozen Page-native HeightRange starts at 64 work-partitioned segments and
    // uses completed GPU timestamps to move between 32/64/96/128 quanta. Capacity
    // pressure may still reduce the ordinary retry limit below this range.
    bool                                    height_fast_drain_adaptive_batching = false;
    // Set only after the accepted HeightRange input has been sealed. Verified
    // candidates advance privately in place, except for bounded maintenance
    // seeds needed by Page checkpointing. The cached composite remains the
    // display owner until terminal publication.
    bool                                    height_fast_drain_input_frozen = false;
    // Private drain still needs an occasional internal seed so a full local
    // Page window can be flattened without exposing progress to rendering.
    uint32_t                                height_fast_drain_checkpoint_page_threshold = 0u;
    // Brush seals only accepted post-Up input; it never borrows Height's
    // disjoint-root proof or adaptive scheduling. The exact suffix identity is
    // migrated only by a verified wire-compaction transaction.
    bool                                    brush_private_drain_supported = false;
    bool                                    brush_input_frozen = false;
    // The session owns the payload; a weak identity cannot retain a completed
    // stroke merely because its GPU display runtime is still cached.
    std::weak_ptr<const GpuPaintPersistentHierarchyWorkingWire> brush_frozen_wire_owner;
    uint64_t                                brush_frozen_update_serial = 0u;
    uint64_t                                brush_frozen_wire_hash = 0u;
    uint64_t                                brush_frozen_wire_base_segment_count = 0u;
    uint32_t                                brush_frozen_segment_count = 0u;
    uint32_t                                brush_frozen_target_state = 0u;
    uint32_t                                brush_checkpoint_page_threshold = 0u;
    // Per-stroke CPU validation diagnostics, independent of GPU timing.
    uint64_t                                brush_input_full_hash_count = 0u;
    uint64_t                                height_fast_drain_next_batch_token = 0u;
    uint64_t                                height_fast_drain_sample_batch_token = 0u;
    uint64_t                                height_fast_drain_sample_update_serial = 0u;
    uint64_t                                height_fast_drain_sample_gpu_us = 0u;
    uint32_t                                height_fast_drain_sample_segment_count = 0u;
    uint32_t                                continuation_pause_count         = 0u;
    uint32_t                                frontier_capacity_hint           = 0u;
    uint32_t                                frontier_capacity_grow_count     = 0u;
    // Brush/Erase root windows are cumulative, independently of the GPU queue.
    uint32_t                                cow_root_override_capacity_hint = 0u;
    uint32_t                                cow_root_override_max_capacity = 0u;
    uint32_t                                cow_root_override_admitted_capacity = 0u;
    // A refused optional growth is not retried indefinitely within this stroke.
    uint32_t                                cow_root_override_growth_ceiling = 0u;
    uint32_t                                cow_override_page_capacity_hint  = 0u;
    // Checkpoint conversion and suffix growth have different allocation
    // targets. Keeping the compact destination separate prevents a pressure
    // checkpoint from erasing the larger, already-proven retry shape. The
    // checkpoint hint may exceed cow_override_page_max_capacity: that maximum
    // bounds one mutable suffix window, whereas a flattening checkpoint must
    // represent the complete live hierarchy accumulated across older windows.
    // The checkpoint path independently validates the resulting virtual-page
    // layout, device limits and exact peak residency before allocating it.
    uint32_t                                cow_checkpoint_page_capacity_hint = 0u;
    // Strict lower bound learned from the most recent COW overflow. This is
    // separate from the requested (normally doubled) capacity so a
    // budget-exact retry can never select the same known-insufficient shape
    // forever.
    uint32_t                                cow_override_page_growth_floor   = 0u;
    uint32_t                                cow_override_page_max_capacity   = 0u;
    uint32_t                                cow_device_page_ceiling          = 0u;
    bool                                    cow_checkpoint_required          = false;
    // A published checkpoint must be reflected in the retained host wire
    // before any later candidate may seed from it. This closes the poll -> new
    // dispatch race that previously left the materialized prefix uncompressed.
    bool                                    checkpoint_wire_compaction_required = false;
    GpuPaintPersistentHierarchyWorkingAdmissionReason
        checkpoint_admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
    // True when the latest checkpoint found no unreachable COW pages in the
    // same READY image. Physical capacity shrink may still have saved bytes,
    // but another checkpoint cannot discover new reachability progress until
    // an ordinary suffix publication or host-wire rebase changes that image.
    bool                                    cow_checkpoint_no_progress       = false;
    uint32_t                                cow_checkpoint_count             = 0u;
    uint64_t                                wire_base_segment_count          = 0u;
    uint32_t                                wire_compaction_count            = 0u;
    uint32_t                                scratch_exact_fit_count          = 0u;
    uint64_t                                scratch_compaction_reclaimed_bytes = 0u;
    GLuint                                  source_header_ssbo               = 0u;
    GLuint                                  source_root_ssbo                 = 0u;
    GLuint source_child_block_ssbo = 0u;
    GLuint source_pool_slot_ssbo = 0u;
    GpuPaintPersistentHierarchyGlView source;
    GpuPaintPersistentHierarchyWorkingGlSet ready;
    GpuPaintPersistentHierarchyWorkingGlSet candidate;

    GLuint segment_ssbo = 0u;
    GLuint fixed_root_ssbo = 0u;
    GLuint frontier_a_ssbo = 0u;
    GLuint frontier_b_ssbo = 0u;
    GLuint control_ssbo = 0u;
    size_t control_capacity_bytes = 0u;
    size_t completion_receipt_capacity_bytes = 0u;
    // One private completion slot is sufficient: only one candidate dispatch
    // can be in flight. It is copied before that candidate's fence and is never
    // bound for rendering or shader writes. Scratch reset retires its storage.
    GLuint completion_receipt_ssbo = 0u;
    GLuint completion_receipt_header_ssbo = 0u;
    uint64_t completion_receipt_serial = 0u;
    uint64_t completion_receipt_stroke_id = 0u;
    uint64_t completion_receipt_update_serial = 0u;
    GpuPaintWorkingDiagnosticVariant completion_receipt_diagnostic_variant = GpuPaintWorkingDiagnosticVariant::None;
    GLuint completion_receipt_program = 0u;
    GLuint history_facet_head_ssbo = 0u;
    GLuint history_node_ssbo = 0u;
    GLuint history_patch_ssbo = 0u;
    size_t segment_capacity_bytes = 0u;
    size_t fixed_root_capacity_bytes = 0u;
    size_t frontier_capacity = 0u;
    size_t history_facet_head_capacity_bytes = 0u;
    size_t history_node_capacity_bytes = 0u;
    size_t history_patch_capacity_bytes = 0u;
    // A residency-pressure checkpoint does not consume the history index. It
    // may therefore retire the model-sized GPU head table while keeping the
    // compact CPU active-facet list authoritative. The next ordinary suffix
    // dispatch clears a fresh table and restores only those active heads with
    // the existing indexed patch mode; this avoids both checkpoint peak
    // residency and a full 8M-facet upload after publication.
    bool history_facet_head_sparse_restore_required = false;
    uint32_t uploaded_segment_count = 0u;
    uint32_t uploaded_root_count = 0u;
    uint32_t history_uploaded_segment_count = 0u;
    uint32_t history_uploaded_facet_count = 0u;
    // A checkpoint rebase copies the retained append-arena suffix entirely on
    // the GPU. The copied records still contain indices from the old epoch;
    // these bounded counts/deltas drive two relocation modes before the next
    // hierarchy dispatch consumes the buffers. Newly appended records are
    // already expressed in the new epoch and are deliberately excluded.
    // Latest copy waiting for host-wire publication. This is separate from
    // cumulative GPU relocation: consecutive pressure checkpoints may compact
    // again before an ordinary compute dispatch can consume that relocation.
    uint32_t prepared_rebase_removed_segment_count = 0u;
    uint32_t prepared_rebase_removed_root_count = 0u;
    uint32_t pending_rebase_removed_segment_count = 0u;
    uint32_t pending_rebase_removed_root_count = 0u;
    uint32_t pending_rebase_segment_count = 0u;
    uint32_t pending_rebase_history_node_count = 0u;
    // Set only after relocation commands have been queued and cleared after a
    // signaled fence confirms a zero-error control record. It prevents a
    // publication failure from silently retaining a partially relocated arena
    // whose host-side pending intent has already been consumed.
    bool append_rebase_relocation_in_flight = false;
    uint64_t pending_rebase_gpu_copy_bytes = 0u;
    uint64_t pending_rebase_scratch_before_bytes = 0u;
    uint64_t pending_rebase_scratch_after_bytes = 0u;
    uint64_t pending_rebase_scratch_reclaimed_bytes = 0u;
    std::vector<uint32_t> history_rebase_head_facets;
    // Facet heads left nonempty by the last committed stroke. Commit handoff
    // resets their CPU entries immediately, then the next stroke invalidates
    // only these GPU entries before publishing its newly-created heads. The
    // two ranges are dispatched in order, so a facet painted in consecutive
    // strokes deterministically ends with the new head without clearing or
    // uploading the model-sized table.
    std::vector<uint32_t> history_cross_stroke_reset_facets;
    // First-touch order of facets whose history chains are nonempty. Keeping
    // this compact list incrementally avoids scanning every model facet or
    // sorting every root when a checkpoint rebases a very long stroke.
    std::vector<uint32_t> history_active_facets;
    GpuPaintHistoryFacetIndex history_facet_head;
    GpuPaintHistoryFacetIndex history_facet_tail;
    std::vector<uint32_t> history_node_segment;
    std::vector<uint32_t> history_node_next;
    // Each history node corresponds to one segment/root pair. Keeping the
    // exact root record avoids a binary root lookup for every cell/history
    // test in a fresh replay.
    std::vector<uint32_t> history_node_root;

    // A bounded query ring keeps profiling non-blocking even when the driver
    // delays timestamp availability beyond hierarchy publication.
    std::array<GpuPaintPersistentHierarchyWorkingTimerQuery, 8>
        gpu_timer_queries;
    bool gpu_timer_initialized = false;
    bool gpu_timer_supported = false;
    uint32_t gpu_timer_next_query = 0u;
    uint64_t gpu_timer_sample_count = 0u;
    uint64_t gpu_timer_unavailable_count = 0u;
    // CPU clock only: the gap includes rendering/event scheduling and GPU
    // completion latency. It must never be reported as pure GPU idle time.
    uint64_t timing_stroke_id = 0u;
    uint64_t timing_last_dispatch_end_us = 0u;
};

// Scheduling evidence includes completed/submitted work and actual changes
// to the next dispatch plan. A diagnostic retry count alone proves no progress.
inline auto gpu_paint_persistent_hierarchy_working_progress_key(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    return std::make_tuple(runtime.publication_serial,
        runtime.wire_base_segment_count, runtime.completion_receipt_serial,
        runtime.cow_checkpoint_count, runtime.frontier_capacity_hint,
        runtime.cow_root_override_capacity_hint, runtime.cow_override_page_capacity_hint,
        runtime.continuation_segment_batch_limit, runtime.continuation_height_root_limit);
}

enum class GpuPaintPersistentHierarchyWorkingRuntimeStatus : uint8_t {
    Success = 0,
    Pending,
    // A publication-verified READY prefix was produced, or a retryable
    // WORK/FRONTIER slice was reduced. The candidate is not commit-complete;
    // callers must retain the newest wire and dispatch the next slice.
    Paused,
    Busy,
    InvalidArgument,
    WrongThread,
    MissingOpenGl43,
    MissingProgram,
    SourceNotReady,
    SourceStale,
    AdmissionRejected,
    BufferCreateFailed,
    BufferCopyFailed,
    ScratchUploadFailed,
    DispatchFailed,
    FenceFailed,
    HeaderReadbackFailed,
    PublicationRejected,
    NoCandidate
};

// The descriptor stream and facet history survive between dispatches. A
// smaller traversal queue cannot recover the bytes occupied by these inputs.
// Budget one bounded queue pair plus patches alongside large height histories.
// The caller still admits the actual image, SSBO limits and migration peak.
inline uint64_t gpu_paint_height_scratch_budget(uint32_t source_facets, uint32_t records,
    uint32_t segments, uint64_t residency_limit)
{
    const uint64_t input = uint64_t(source_facets) * sizeof(uint32_t) +
        uint64_t(records) * (sizeof(GpuPaintSparseFixedPointRootGpuRecord) + 4u * sizeof(uint32_t)) +
        uint64_t(segments) * sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord);
    constexpr uint64_t queue_allowance = 64ull << 20u;
    return std::min(residency_limit,
                    std::max(kGpuPaintWorkingScratchDefaultBytes, input + queue_allowance));
}

struct GpuPaintPersistentHierarchyWorkingRuntimeOptions
{
    GpuPaintWorkingDiagnosticVariant diagnostic_variant = GpuPaintWorkingDiagnosticVariant::None;
    bool archive_page_checkpoints = false;
    // Page-native operations publish canonical COW roots/pages and receipts.
    // Brush/Erase, HeightRange and RegionCells share
    // this authority contract, with operation-specific scheduling below.
    bool page_native_fast_path = false;
    // Frozen HeightRange only: enlarge checkpoint windows and enable adaptive
    // drain batching. Ordinary Brush/Erase keeps its low-latency live policy.
    bool page_native_height_fast_path = false;
    uint32_t archive_checkpoint_pages = 65'536u;
    uint64_t scratch_budget_bytes = kGpuPaintWorkingScratchDefaultBytes;
    // Total live bytes include the borrowed immutable source plus both owned
    // COW layers and scratch. Admission is conservative so W2 cannot exceed
    // the sparse budget during ping-pong warm-up or capacity growth.
    uint64_t total_residency_budget_bytes = kGpuPaintMemoryFallbackBudgetBytes;
    uint32_t frontier_capacity            = 1'048'576u;
    // Brush/Erase only. These are mutable root reserves in addition to any
    // mandatory canonical seed, clamped by source facets and byte admission.
    // The maximum is a ceiling, not a startup allocation.
    uint32_t cow_root_override_initial_capacity = 1'048'576u;
    uint32_t cow_root_override_max_capacity = 4'194'304u;
    uint32_t max_cell_visits              = 16'000'000u;
    uint32_t max_segment_cell_tests       = 16'000'000u;
    // Once a cell cursor exists, use a smaller per-frame quantum so a difficult
    // sliver cannot monopolize the render thread with repeated ~100 ms slices.
    uint32_t continuation_max_cell_visits = 2'000'000u;
    uint32_t continuation_max_segment_cell_tests = 2'000'000u;
    // Source triangle count does not bound committed subdivision density.
    // Every tool starts with a bounded COW window and grows only on demand.
    uint32_t cow_override_page_initial_capacity = 262'144u;
    // A first dispatch with no publication-verified READY may shrink its
    // empty COW reserve to this floor when the committed source leaves too
    // little budget for the preferred initial shape. Any real overflow grows
    // from the shader-observed requirement; published pages are never shrunk
    // by this startup-only policy.
    uint32_t cow_override_page_minimum_capacity = 65'536u;
    // Hard ceiling for one mutable COW suffix window. A standalone checkpoint
    // image is cumulative immutable state and may legitimately be larger than
    // this window; dispatch_cow_checkpoint() admits that one-off destination
    // against its exact residency and device shape instead of truncating it.
    uint32_t cow_override_page_max_capacity     = 1'048'576u;
    // Host-side P2 quantum. This is intentionally independent from the shader
    // watchdog counters: the common long-stroke path publishes bounded exact
    // prefixes before those counters become correctness boundaries. A rejected
    // multi-segment slice is retried with a halved quantum down to one segment.
    uint32_t max_segments_per_continuation_slice = 32u;
    // Allow a stale ping-pong delta to catch READY and advance in one dispatch.
    // Zero uses the ordinary cap; adaptive pressure reduction bounds both caps.
    uint32_t max_segments_per_catch_up_slice = 0u;
    // Optional quantum for paged brush descriptors containing exactly ONE
    // source root. Runtime verifies the contiguous run before using these
    // caps, so an older unsplit sample can never inherit a root-count budget.
    uint32_t max_single_root_segments_per_slice = 0u;
    uint32_t max_single_root_segments_per_catch_up_slice = 0u;
    bool     use_history_index                   = true;
    // Mode 1 remains an exact reference for differential regression.
    bool     use_incremental_history_index       = true;
    // Differential native tests may retain the old fixed-pass carry schedule.
    bool     suspend_work_cursor                 = true;
};

// A small source mesh may already contain millions of committed height cells.
// Keep startup/minimum reserves independent of that mesh classification; only
// growth ceilings differ. Empty reserve must never prevent the first brush
// sample from reaching the existing overflow/streaming continuation protocol.
inline GpuPaintPersistentHierarchyWorkingRuntimeOptions
    gpu_paint_persistent_hierarchy_working_options_for_source(
        size_t source_facet_count, bool height_range,
        uint64_t residency_budget_bytes = kGpuPaintMemoryFallbackBudgetBytes,
        bool paged_brush_root_batches = false,
        bool page_native_fast_path = false,
        bool allow_height_fast_drain = true)
{
    GpuPaintPersistentHierarchyWorkingRuntimeOptions options;
    // Device policy is independent of source facet count. Keep this explicit
    // argument so reference tests remain deterministic without a GL context.
    options.total_residency_budget_bytes = residency_budget_bytes;
    options.page_native_fast_path = page_native_fast_path;
    options.page_native_height_fast_path =
        height_range && options.page_native_fast_path && allow_height_fast_drain;
    if (height_range) {
        options.archive_page_checkpoints = true;
        // A scheduling target, not an allocation grant. Repeated 64K windows
        // rebuild cumulative archive metadata and pending wire hundreds of
        // times on a dense height band. Scale the bounded window with the
        // frozen residency policy; exact peak admission may still shrink it.
        const uint32_t ordinary_archive_pages = static_cast<uint32_t>(
            std::clamp<uint64_t>(
                residency_budget_bytes / 8192u, 65'536u, 262'144u));
        const GpuPaintHeightFastDrainPlan fast_drain =
            gpu_paint_height_fast_drain_plan(residency_budget_bytes,
                options.page_native_height_fast_path, ordinary_archive_pages);
        options.archive_checkpoint_pages = fast_drain.archive_checkpoint_pages;
        if (options.page_native_height_fast_path) {
            options.cow_override_page_max_capacity =
                kGpuPaintHeightFastDrainArchiveMaximumPages;
            // Start with the admitted fast-window preference. Beginning at
            // 256K forced a checkpoint/replay before the first large window.
            // Exact peak/device admission may still reduce this allocation.
            options.cow_override_page_initial_capacity =
                options.archive_checkpoint_pages;
        }
        // Each height segment is already work-partitioned (131072 estimated
        // visits). Amortize publication/validation across a bounded group;
        // runtime overflow halves this quantum and retains exact continuations.
        options.max_segments_per_continuation_slice = fast_drain.continuation_segment_count;
        options.max_segments_per_catch_up_slice = fast_drain.catch_up_segment_count;
        options.max_cell_visits = 2'000'000u;
        options.max_segment_cell_tests = 2'000'000u;
    } else {
        if (paged_brush_root_batches) {
            // Previously 32 descriptors meant 32 complete brush samples.
            // After root partitioning that became only 32 source roots.
            // Bound the initial frontier to 4096 / 8192 root records, below
            // the existing frontier capacity; shader work limits, pinning and
            // overflow continuations remain the hard bounds for dense trees.
            options.max_single_root_segments_per_slice = 4096u;
            options.max_single_root_segments_per_catch_up_slice = 8192u;
        }
        if (source_facet_count <= 100000u) {
            constexpr uint32_t small_mesh_working_pages = 2'097'152u;
            options.cow_override_page_max_capacity = small_mesh_working_pages;
        }
    }
    return options;
}

struct GpuPaintWorkingWireRetention {
    uint32_t retained = kGpuPaintPersistentHierarchyWorkingWireRetainedReadySegments;
    uint32_t threshold = kGpuPaintPersistentHierarchyWorkingWireCompactionThreshold;
};

inline GpuPaintWorkingWireRetention gpu_paint_working_wire_retention(
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options)
{
    const uint64_t quantum = std::max(options.max_single_root_segments_per_slice,
        options.max_single_root_segments_per_catch_up_slice);
    const uint64_t max_count = std::numeric_limits<uint32_t>::max();
    GpuPaintWorkingWireRetention result;
    result.retained = uint32_t(std::min(max_count, std::max<uint64_t>(result.retained, quantum + 1u)));
    result.threshold = uint32_t(std::min(max_count, std::max<uint64_t>(result.threshold, quantum * 4u)));
    return result;
}

struct GpuPaintWorkingSliceLimits {
    uint32_t normal = 0u;
    uint32_t catch_up = 0u;
    bool single_root_brush = false;
};

// Inspect at most the configured root quantum, never the entire pending wire.
// Mixed epochs can retain old multi-root descriptors ahead of new root batches.
inline GpuPaintWorkingSliceLimits gpu_paint_working_slice_limits(
    const GpuPaintPersistentHierarchyWorkingWire& wire, uint32_t applied,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options, bool paged,
    bool sealed_brush = false)
{
    GpuPaintWorkingSliceLimits result{options.max_segments_per_continuation_slice,
        options.max_segments_per_catch_up_slice, false};
    if (!paged || options.max_single_root_segments_per_slice == 0u ||
        applied >= wire.segments.size())
        return result;
    const uint32_t cap = std::max(options.max_single_root_segments_per_slice,
        options.max_single_root_segments_per_catch_up_slice);
    const size_t end = applied + std::min<size_t>(cap, wire.segments.size() - applied);
    if (wire.segments[applied].operation == uint32_t(GpuPaintWorkingOperation::RegionCells)) {
        // Region descriptors contain complete facet spans, not whole brush
        // samples. Charge every selected leaf record, including multi-leaf
        // spans, while retaining each descriptor as an indivisible unit.
        uint32_t records = 0u, normal = 0u, catch_up = 0u;
        for (size_t i = applied; i < end; ++i) {
            const auto& segment = wire.segments[i];
            if (segment.operation != uint32_t(GpuPaintWorkingOperation::RegionCells) ||
                segment.root_count == 0u || segment.root_count > cap - records)
                break;
            records += segment.root_count;
            ++catch_up;
            if (records <= options.max_single_root_segments_per_slice)
                normal = catch_up;
        }
        // Production's 4096-record normal budget fits its largest facet span.
        // A smaller diagnostic budget still runs one indivisible descriptor;
        // the existing pin, allocation and shader watchdog admission applies.
        result.normal = std::max(1u, normal);
        result.catch_up = std::max(1u, catch_up);
        return result;
    }
    // Once the input is sealed there is no live preview deadline. Reuse the
    // admitted catch-up quantum, charging actual roots even for short packets.
    // Ordered-facet, pin and GPU work limits still trim this proposed prefix.
    if (sealed_brush && options.page_native_fast_path &&
        wire.segments[applied].operation == uint32_t(GpuPaintWorkingOperation::Brush)) {
        const uint32_t packets = std::max(options.max_segments_per_continuation_slice,
                                          options.max_segments_per_catch_up_slice);
        uint32_t roots = 0u, count = 0u;
        for (size_t i = applied; i < end && count < packets; ++i) {
            const auto& packet = wire.segments[i];
            if (packet.operation != uint32_t(GpuPaintWorkingOperation::Brush) ||
                packet.root_count == 0u || packet.root_count > cap - roots)
                break;
            roots += packet.root_count;
            ++count;
        }
        if (count > result.normal && roots > count)
            return {count, count, false};
    }
    uint32_t count = 0u;
    for (size_t i = applied; i < end; ++i) {
        const auto& segment = wire.segments[i];
        if ((segment.operation != uint32_t(GpuPaintWorkingOperation::Brush) &&
             segment.operation != uint32_t(GpuPaintWorkingOperation::RegionCells)) || segment.root_count != 1u)
            break;
        ++count;
    }
    if (count != 0u) {
        result.normal = std::min(count, options.max_single_root_segments_per_slice);
        result.catch_up = std::min(count, cap);
        result.single_root_brush = true;
    }
    return result;
}

// Only call for an append-compatible candidate and READY from the same epoch.
// The arithmetic is bounded by requested_count, including UINT32_MAX.
inline uint32_t gpu_paint_persistent_hierarchy_catch_up_slice_limit(
    uint32_t requested_count, uint32_t applied_count, uint32_t ready_count,
    uint32_t normal_limit, uint32_t catch_up_limit, uint32_t adaptive_limit)
{
    const uint32_t normal = std::max(1u, std::min(normal_limit, adaptive_limit));
    if (applied_count >= requested_count || ready_count < applied_count || ready_count > requested_count)
        return normal;
    // Catch up the stale ping-pong buffer AND advance one full normal quantum.
    // Advancing only READY+1 recreated one-batch steps after every other group.
    const uint32_t target = ready_count + std::min(normal, requested_count - ready_count);
    const uint32_t cap = std::max(1u, std::min(adaptive_limit, std::max(normal_limit, catch_up_limit)));
    return std::min(cap, std::max(normal, target - applied_count));
}

// Amortized growth remains the common path while there is ample residency.
// Inside this headroom, a growing wire/history buffer uses the exact required
// capacity instead of spending the remaining budget on unused 1.5x slack.
inline constexpr uint64_t
    kGpuPaintPersistentHierarchyResidencyExactFitHeadroomBytes =
        16ull * 1024ull * 1024ull;

// Keep one small growth quantum free after fitting a fresh stroke. This is
// intentionally much smaller than the normal exact-fit threshold: startup
// admission needs only enough room to accept a few new records before an
// observed-count COW growth retry can make a better decision.
inline constexpr uint64_t
    kGpuPaintPersistentHierarchyInitialCapacityHeadroomBytes =
        1ull * 1024ull * 1024ull;
inline constexpr uint32_t
    kGpuPaintPersistentHierarchyInitialCapacityBucket = 65'536u;

// Page payload in both ping-pong images. Bitmap savings are deliberately
// omitted from shrink/growth estimates, so a requested peak is reduced only
// by bytes guaranteed to disappear. Admission still charges the exact bitmap.
inline constexpr uint64_t kGpuPaintPersistentHierarchyCowPeakBytesPerPage =
    2ull * (sizeof(GpuPaintSparseChildBlock) + sizeof(GpuPaintSparsePoolSlot));
static_assert(kGpuPaintPersistentHierarchyCowPeakBytesPerPage == 160u);

// The allocator stops at the first failing reservation, so capacity+1 is not
// an estimate of the whole rejected slice's demand. Preserve a material growth
// floor across startup rebalancing; otherwise a saturated slice can be replayed
// once per page for minutes without publishing any prefix.
inline uint32_t gpu_paint_persistent_hierarchy_cow_retry_floor(
    uint32_t current_capacity, uint32_t allocation_cursor,
    uint32_t previous_floor, uint32_t maximum_capacity)
{
    if (current_capacity == 0u || current_capacity >= maximum_capacity)
        return current_capacity;
    const uint64_t quantum = std::max<uint64_t>(
        kGpuPaintPersistentHierarchyInitialCapacityBucket, current_capacity / 4u);
    const uint64_t required = std::max({uint64_t(current_capacity) + quantum,
        uint64_t(allocation_cursor), uint64_t(previous_floor)});
    return static_cast<uint32_t>(std::min<uint64_t>(required, maximum_capacity));
}

// A layered READY must be archived before a larger child can be allocated.
// Carry the observed growth demand as a preference, never as a post-checkpoint
// allocation floor: the archived prefix is complete and its empty child may
// shrink again when exact device/residency admission requires it.
inline uint32_t gpu_paint_persistent_hierarchy_checkpoint_growth_preference(
    uint32_t current_capacity, uint32_t allocation_cursor,
    uint32_t previous_preference, uint32_t maximum_capacity)
{
    if (maximum_capacity == 0u) return 0u;
    const uint64_t doubled = std::min<uint64_t>(
        uint64_t(current_capacity) * 2u, maximum_capacity);
    return static_cast<uint32_t>(std::min<uint64_t>(maximum_capacity,
        std::max({doubled, uint64_t(previous_preference), uint64_t(
            gpu_paint_persistent_hierarchy_cow_retry_floor(
                current_capacity, allocation_cursor, 0u, maximum_capacity))})));
}

inline uint32_t gpu_paint_persistent_hierarchy_checkpoint_resume_preference(
    uint32_t archive_window_target, uint32_t growth_preference,
    uint32_t minimum_capacity, uint32_t maximum_capacity)
{
    if (minimum_capacity > maximum_capacity || maximum_capacity == 0u) return 0u;
    return std::clamp(std::max(archive_window_target, growth_preference),
        minimum_capacity, maximum_capacity);
}

// FRONTIER and COW pages may fill in the same kernel. That combination is still
// recoverable capacity pressure when both resources can grow; it is not a
// corrupt hierarchy. Shader faults retain their own recovery gates.
inline bool gpu_paint_persistent_hierarchy_frontier_growth_allowed(
    uint32_t error_flags, uint32_t overflow_flags,
    uint32_t frontier_capacity, bool cow_pages_can_grow)
{
    const uint32_t frontier = kGpuPaintPersistentHierarchyWorkingOverflowFrontier;
    const uint32_t cow = kGpuPaintPersistentHierarchyWorkingOverflowCowOverride;
    const uint32_t allowed = frontier | cow | kGpuPaintPersistentHierarchyWorkingOverflowWork;
    return error_flags == 0u &&
        (overflow_flags & frontier) != 0u && (overflow_flags & ~allowed) == 0u &&
        ((overflow_flags & cow) == 0u || cow_pages_can_grow) &&
        frontier_capacity != 0u && frontier_capacity < kGpuPaintPersistentHierarchyWorkingMaxFrontier;
}

// Binding 13 packs root override dirty bits followed by page dirty bits.
// The capacity is in uint words.
inline uint64_t gpu_paint_persistent_hierarchy_page_dirty_bitmap_word_capacity(
    uint32_t root_override_capacity, uint32_t page_override_capacity)
{
    return (static_cast<uint64_t>(root_override_capacity) + 31u) / 32u +
           (static_cast<uint64_t>(page_override_capacity) + 31u) / 32u;
}

// Only an empty startup window may shrink. Once GPU overflow has supplied a
// larger frontier requirement, keep it as a floor to avoid shrink/grow retries.
inline uint32_t gpu_paint_persistent_hierarchy_smaller_startup_frontier(
    uint32_t requested, uint32_t input_roots, uint32_t growth_count)
{
    const uint32_t floor = std::max(65'536u, input_roots);
    if (growth_count != 0u || requested <= floor)
        return 0u;
    return std::max(floor, requested / 2u);
}

struct GpuPaintPersistentHierarchyInitialCapacityPlan {
    bool     valid = false;
    bool     rebalanced = false;
    uint32_t requested_cow_page_capacity = 0u;
    uint32_t selected_cow_page_capacity = 0u;
    uint64_t requested_peak_residency_bytes = 0u;
    uint64_t selected_peak_residency_bytes = 0u;
    uint64_t budget_headroom_bytes = 0u;
    uint64_t peak_bytes_saved = 0u;
};

// Only empty startup reserves may shrink. Bucketed COW reductions preserve
// a real retry floor; exact residency, including dirty bitmaps, is re-admitted.
inline GpuPaintPersistentHierarchyInitialCapacityPlan
gpu_paint_plan_persistent_hierarchy_initial_capacities(
    uint32_t requested_cow_page_capacity,
    uint32_t minimum_cow_page_capacity,
    uint64_t requested_peak_residency_bytes,
    uint64_t residency_budget_bytes,
    uint64_t reserved_headroom_bytes =
        kGpuPaintPersistentHierarchyInitialCapacityHeadroomBytes,
    uint32_t capacity_bucket =
        kGpuPaintPersistentHierarchyInitialCapacityBucket)
{
    GpuPaintPersistentHierarchyInitialCapacityPlan result;
    result.requested_cow_page_capacity = requested_cow_page_capacity;
    result.selected_cow_page_capacity = requested_cow_page_capacity;
    result.requested_peak_residency_bytes =
        requested_peak_residency_bytes;
    result.selected_peak_residency_bytes =
        requested_peak_residency_bytes;
    if (requested_cow_page_capacity == 0u ||
        minimum_cow_page_capacity == 0u ||
        minimum_cow_page_capacity > requested_cow_page_capacity ||
        requested_peak_residency_bytes == 0u ||
        residency_budget_bytes == 0u || capacity_bucket == 0u)
        return result;

    const auto fit_to_budget = [&](uint64_t target_budget,
                                   auto& choice) {
        uint64_t peak = requested_peak_residency_bytes;
        uint32_t cow_page_capacity = requested_cow_page_capacity;

        const auto shrink_bucketed = [&](uint64_t bytes_per_unit,
                                         uint32_t minimum_capacity,
                                         uint32_t& capacity) {
            if (peak <= target_budget || capacity <= minimum_capacity)
                return;
            const uint64_t overage = peak - target_budget;
            const uint64_t units_needed =
                overage / bytes_per_unit +
                (overage % bytes_per_unit != 0u ? 1u : 0u);
            const uint64_t maximum_reduction =
                static_cast<uint64_t>(capacity - minimum_capacity);
            const uint64_t bounded_reduction =
                std::min(units_needed, maximum_reduction);
            uint64_t selected =
                static_cast<uint64_t>(capacity) - bounded_reduction;
            selected = selected / capacity_bucket * capacity_bucket;
            selected = std::max<uint64_t>(selected, minimum_capacity);
            if (selected >= capacity)
                return;
            const uint64_t released =
                static_cast<uint64_t>(capacity) - selected;
            const uint64_t saved = released * bytes_per_unit;
            peak = saved < peak ? peak - saved : 0u;
            capacity = static_cast<uint32_t>(selected);
        };

        shrink_bucketed(kGpuPaintPersistentHierarchyCowPeakBytesPerPage,
                        minimum_cow_page_capacity, cow_page_capacity);
        if (peak > target_budget || peak > residency_budget_bytes)
            return false;

        choice.valid = true;
        choice.rebalanced =
            cow_page_capacity != requested_cow_page_capacity;
        choice.selected_cow_page_capacity = cow_page_capacity;
        choice.selected_peak_residency_bytes = peak;
        choice.budget_headroom_bytes = residency_budget_bytes - peak;
        choice.peak_bytes_saved = requested_peak_residency_bytes - peak;
        return true;
    };

    if (reserved_headroom_bytes < residency_budget_bytes &&
        fit_to_budget(residency_budget_bytes - reserved_headroom_bytes,
                      result))
        return result;
    result.valid = false;
    result.rebalanced = false;
    result.selected_cow_page_capacity = requested_cow_page_capacity;
    result.selected_peak_residency_bytes =
        requested_peak_residency_bytes;
    result.budget_headroom_bytes = 0u;
    result.peak_bytes_saved = 0u;
    fit_to_budget(residency_budget_bytes, result);
    return result;
}

enum class GpuPaintPersistentHierarchyScratchGrowthPolicy : uint8_t {
    Rejected = 0u,
    Amortized,
    ExactFit
};

enum class GpuPaintPersistentHierarchyScratchBufferCapacityAction : uint8_t {
    Rejected = 0u,
    Reuse,
    Allocate
};

struct GpuPaintPersistentHierarchyScratchBufferCapacityChoice {
    GpuPaintPersistentHierarchyScratchBufferCapacityAction action =
        GpuPaintPersistentHierarchyScratchBufferCapacityAction::Rejected;
    uint64_t capacity_bytes = 0u;
};

// Leave enough room for several newly accepted segment/root records between
// planning and retry. If that reserve cannot admit even one page, the planner
// retries against the exact budget before rejecting.
inline constexpr uint64_t
    kGpuPaintPersistentHierarchyCowGrowthHeadroomBytes =
        1ull * 1024ull * 1024ull;

enum class GpuPaintPersistentHierarchyCowGrowthPolicy : uint8_t {
    Rejected = 0u,
    Requested,
    BudgetExactFit
};

struct GpuPaintPersistentHierarchyCowGrowthChoice {
    GpuPaintPersistentHierarchyCowGrowthPolicy policy =
        GpuPaintPersistentHierarchyCowGrowthPolicy::Rejected;
    uint32_t selected_page_capacity = 0u;
    uint64_t selected_peak_residency_bytes = 0u;
    uint64_t budget_headroom_bytes = 0u;
    uint64_t peak_bytes_saved = 0u;
};

// The requested peak has already been computed for requested_page_capacity
// using the exact scratch shape for one immutable wire. COW payload storage
// is linear in page capacity; bitmap savings are conservatively omitted when
// selecting an affordable non-power-of-two capacity without another GL
// allocation attempt. minimum_required_page_capacity must include the dispatch
// floor (including any canonical seed) and overflow-learned demand as well as
// current + 1. A small committed seed alone does not define a legal retry size.
inline GpuPaintPersistentHierarchyCowGrowthChoice
gpu_paint_choose_persistent_hierarchy_cow_growth(
    uint32_t current_page_capacity,
    uint32_t minimum_required_page_capacity,
    uint32_t requested_page_capacity,
    uint32_t maximum_page_capacity,
    uint64_t requested_peak_residency_bytes,
    uint64_t residency_budget_bytes,
    uint64_t reserved_headroom_bytes =
        kGpuPaintPersistentHierarchyCowGrowthHeadroomBytes)
{
    GpuPaintPersistentHierarchyCowGrowthChoice result;
    if (current_page_capacity == 0u ||
        current_page_capacity >= maximum_page_capacity ||
        minimum_required_page_capacity <= current_page_capacity ||
        minimum_required_page_capacity > requested_page_capacity ||
        requested_page_capacity <= current_page_capacity ||
        requested_page_capacity > maximum_page_capacity ||
        requested_peak_residency_bytes == 0u ||
        residency_budget_bytes == 0u)
        return result;

    const auto choose_for_budget = [&](uint64_t target_budget,
                                       auto& choice) {
        uint64_t pages_to_remove = 0u;
        if (requested_peak_residency_bytes > target_budget) {
            const uint64_t overage =
                requested_peak_residency_bytes - target_budget;
            pages_to_remove =
                overage / kGpuPaintPersistentHierarchyCowPeakBytesPerPage +
                (overage %
                         kGpuPaintPersistentHierarchyCowPeakBytesPerPage !=
                     0u ?
                     1u : 0u);
        }
        const uint64_t requested_capacity = requested_page_capacity;
        if (pages_to_remove >= requested_capacity)
            return false;
        const uint64_t selected_capacity =
            requested_capacity - pages_to_remove;
        if (selected_capacity < minimum_required_page_capacity ||
            selected_capacity > maximum_page_capacity)
            return false;
        const uint64_t saved_bytes = pages_to_remove *
            kGpuPaintPersistentHierarchyCowPeakBytesPerPage;
        if (saved_bytes > requested_peak_residency_bytes)
            return false;
        const uint64_t selected_peak =
            requested_peak_residency_bytes - saved_bytes;
        if (selected_peak > target_budget ||
            selected_peak > residency_budget_bytes)
            return false;
        choice.policy = pages_to_remove == 0u ?
            GpuPaintPersistentHierarchyCowGrowthPolicy::Requested :
            GpuPaintPersistentHierarchyCowGrowthPolicy::BudgetExactFit;
        choice.selected_page_capacity =
            static_cast<uint32_t>(selected_capacity);
        choice.selected_peak_residency_bytes = selected_peak;
        choice.budget_headroom_bytes =
            residency_budget_bytes - selected_peak;
        choice.peak_bytes_saved = saved_bytes;
        return true;
    };

    if (reserved_headroom_bytes < residency_budget_bytes &&
        choose_for_budget(residency_budget_bytes - reserved_headroom_bytes,
                          result))
        return result;
    result = {};
    choose_for_budget(residency_budget_bytes, result);
    return result;
}

// planned_capacity_bytes is an admitted allocation target, not a required
// physical identity. History-patch planning deliberately uses a conservative
// pending-root upper bound; after host coalescing, the actual patch stream may
// already fit an existing buffer whose capacity is smaller than that bound.
// Requiring current == planned in that case converts a no-allocation reuse into
// a false BufferCreateFailed and fatally freezes the otherwise valid READY.
inline GpuPaintPersistentHierarchyScratchBufferCapacityChoice
gpu_paint_choose_persistent_hierarchy_scratch_buffer_capacity(
    bool buffer_resident,
    uint64_t current_capacity_bytes,
    uint64_t required_capacity_bytes,
    uint64_t planned_capacity_bytes,
    uint64_t maximum_capacity_bytes)
{
    GpuPaintPersistentHierarchyScratchBufferCapacityChoice result;
    if (required_capacity_bytes == 0u || maximum_capacity_bytes == 0u ||
        required_capacity_bytes > maximum_capacity_bytes ||
        planned_capacity_bytes < required_capacity_bytes)
        return result;

    if (buffer_resident &&
        current_capacity_bytes >= required_capacity_bytes &&
        current_capacity_bytes <= maximum_capacity_bytes) {
        result.action =
            GpuPaintPersistentHierarchyScratchBufferCapacityAction::Reuse;
        result.capacity_bytes = current_capacity_bytes;
        return result;
    }

    if (planned_capacity_bytes > maximum_capacity_bytes)
        return result;

    result.action =
        GpuPaintPersistentHierarchyScratchBufferCapacityAction::Allocate;
    result.capacity_bytes = planned_capacity_bytes;
    return result;
}

struct GpuPaintPersistentHierarchyScratchGrowthChoice {
    GpuPaintPersistentHierarchyScratchGrowthPolicy policy =
        GpuPaintPersistentHierarchyScratchGrowthPolicy::Rejected;
    uint64_t selected_scratch_bytes = 0u;
    uint64_t selected_peak_residency_bytes = 0u;
    uint64_t saved_scratch_bytes = 0u;
};

struct GpuPaintPersistentHierarchyScratchCompactionPlan {
    bool     valid = false;
    uint64_t before_bytes = 0u;
    uint64_t retained_bytes = 0u;
    uint64_t reclaimed_bytes = 0u;
};

// A rolling checkpoint materializes the completed prefix into READY. The live
// segment/root/history suffix is GPU-compacted into a fresh append epoch while
// the transient patch buffer is discarded. The optional compacted capacities
// make reclaimed-byte accounting exact without exposing GL objects here.
inline GpuPaintPersistentHierarchyScratchCompactionPlan
gpu_paint_plan_persistent_hierarchy_scratch_compaction(
    uint64_t segment_bytes,
    uint64_t fixed_root_bytes,
    uint64_t one_frontier_bytes,
    uint64_t history_head_bytes,
    uint64_t history_node_bytes,
    uint64_t history_patch_bytes,
    uint64_t control_bytes,
    uint64_t compacted_segment_bytes = 0u,
    uint64_t compacted_fixed_root_bytes = 0u,
    uint64_t compacted_history_node_bytes = 0u)
{
    GpuPaintPersistentHierarchyScratchCompactionPlan result;
    const auto add = [](uint64_t value, uint64_t& total) {
        if (value > std::numeric_limits<uint64_t>::max() - total)
            return false;
        total += value;
        return true;
    };
    if (!add(one_frontier_bytes, result.retained_bytes) ||
        !add(one_frontier_bytes, result.retained_bytes) ||
        !add(history_head_bytes, result.retained_bytes) ||
        !add(control_bytes, result.retained_bytes) ||
        !add(compacted_segment_bytes, result.retained_bytes) ||
        !add(compacted_fixed_root_bytes, result.retained_bytes) ||
        !add(compacted_history_node_bytes, result.retained_bytes))
        return {};
    if (!add(one_frontier_bytes, result.before_bytes) ||
        !add(one_frontier_bytes, result.before_bytes) ||
        !add(history_head_bytes, result.before_bytes) ||
        !add(control_bytes, result.before_bytes) ||
        !add(segment_bytes, result.before_bytes) ||
        !add(fixed_root_bytes, result.before_bytes) ||
        !add(history_node_bytes, result.before_bytes) ||
        !add(history_patch_bytes, result.before_bytes))
        return {};
    if (result.retained_bytes > result.before_bytes)
        return {};
    result.reclaimed_bytes = result.before_bytes - result.retained_bytes;
    result.valid = true;
    return result;
}

// Pure P3 admission choice shared with CPU-only tests. exact_* describes the
// same allocation using current-or-required capacities (no speculative growth),
// while amortized_* includes normal 1.5x growth. Rejected means even exact-fit
// cannot satisfy both budgets and a publication-verified rolling checkpoint is
// required before retrying the suffix.
inline GpuPaintPersistentHierarchyScratchGrowthChoice
gpu_paint_choose_persistent_hierarchy_scratch_growth(
    uint64_t amortized_scratch_bytes,
    uint64_t exact_scratch_bytes,
    uint64_t scratch_budget_bytes,
    uint64_t amortized_peak_residency_bytes,
    uint64_t exact_peak_residency_bytes,
    uint64_t residency_budget_bytes)
{
    GpuPaintPersistentHierarchyScratchGrowthChoice result;
    if (scratch_budget_bytes == 0u || residency_budget_bytes == 0u ||
        amortized_peak_residency_bytes == 0u ||
        exact_peak_residency_bytes == 0u ||
        exact_scratch_bytes > amortized_scratch_bytes ||
        exact_peak_residency_bytes > amortized_peak_residency_bytes)
        return result;

    const bool exact_admitted =
        exact_scratch_bytes <= scratch_budget_bytes &&
        exact_peak_residency_bytes <= residency_budget_bytes;
    if (!exact_admitted)
        return result;

    const bool amortized_admitted =
        amortized_scratch_bytes <= scratch_budget_bytes &&
        amortized_peak_residency_bytes <= residency_budget_bytes;
    const uint64_t exact_fit_headroom = std::min(
        kGpuPaintPersistentHierarchyResidencyExactFitHeadroomBytes,
        residency_budget_bytes / 64u);
    const bool near_residency_budget =
        amortized_peak_residency_bytes <= residency_budget_bytes &&
        residency_budget_bytes - amortized_peak_residency_bytes <=
            exact_fit_headroom;
    const bool exact_saves_space =
        exact_scratch_bytes < amortized_scratch_bytes;
    if (!amortized_admitted ||
        (near_residency_budget && exact_saves_space)) {
        result.policy =
            GpuPaintPersistentHierarchyScratchGrowthPolicy::ExactFit;
        result.selected_scratch_bytes = exact_scratch_bytes;
        result.selected_peak_residency_bytes = exact_peak_residency_bytes;
        result.saved_scratch_bytes =
            amortized_scratch_bytes - exact_scratch_bytes;
        return result;
    }

    result.policy =
        GpuPaintPersistentHierarchyScratchGrowthPolicy::Amortized;
    result.selected_scratch_bytes = amortized_scratch_bytes;
    result.selected_peak_residency_bytes =
        amortized_peak_residency_bytes;
    return result;
}

struct GpuPaintPersistentHierarchyWorkingRuntimeReport
{
    GpuPaintPersistentHierarchyWorkingRuntimeStatus status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument;
    GpuPaintPersistentHierarchyWorkingStatus wire_status =
        GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
    GLenum gl_error = GL_NO_ERROR;
    uint64_t update_serial = 0u;
    uint64_t scratch_bytes = 0u;
    uint64_t scratch_amortized_bytes = 0u;
    uint64_t scratch_exact_bytes = 0u;
    // Temporary old-prefix residency charged while a larger append buffer is
    // allocated, copied entirely on the GPU, and atomically swapped in.
    uint64_t scratch_append_migration_bytes = 0u;
    uint64_t scratch_budget_bytes = 0u;
    uint64_t total_residency_bytes = 0u;
    uint64_t total_residency_amortized_bytes = 0u;
    uint64_t total_residency_exact_bytes = 0u;
    uint64_t phase0_owner_resident_bytes = 0u;
    uint64_t working_reserved_bytes = 0u;
    uint64_t seed_update_serial = 0u;
    uint32_t root_count = 0u;
    uint32_t page_capacity = 0u;
    uint32_t allocation_count = 0u;
    uint32_t validation_ready_page_count = 0u;
    uint32_t observed_publication_state = 0u;
    uint32_t error_flags = 0u;
    uint32_t overflow_flags = 0u;
    // One working set; planned admission values are explicitly distinguished
    // from actual allocations. Prewarm owns prewarm_set_count identical sets.
    bool evidence_allocation_planned = false;
    GpuPaintDispatchEvidenceLayout dispatch_evidence_layout = GpuPaintDispatchEvidenceLayout::None;
    uint32_t page_dirty_bitmap_word_capacity = 0u;
    uint64_t page_dirty_bitmap_bytes = 0u;
    uint32_t visited_cell_count                    = 0u;
    uint32_t level_pass_count = 0u, work_quota_pass = 0u;
    uint32_t carried_frontier_count = 0u, work_cursor_suspended = 0u;
    uint32_t segment_cell_test_count               = 0u;
    uint32_t state_write_count                     = 0u;
    uint32_t uniform_override_count                = 0u;
    uint32_t boundary_terminal_count               = 0u;
    GpuPaintWorkingDiagnosticVariant diagnostic_variant = GpuPaintWorkingDiagnosticVariant::None;
    bool copy_birth_diagnostic_observed = false;
    // Counts are unknown unless valid. Completed physical events are not
    // proof of successful authority publication, unique pages or safe unpinning.
    bool copy_birth_diagnostic_valid = false;
    const char* copy_birth_diagnostic_reason = "not_selected";
    uint32_t accounted_inherited_copy_events = 0u;
    uint32_t accounted_uniform_birth_events = 0u;
    uint32_t requested_segment_count               = 0u;
    uint32_t applied_segment_count                 = 0u;
    uint32_t slice_base_segment_count              = 0u;
    uint32_t slice_segment_count                   = 0u;
    uint32_t continuation_pause_count              = 0u;
    uint32_t frontier_capacity                      = 0u;
    uint32_t frontier_capacity_grow_count           = 0u;
    uint32_t cow_root_override_count               = 0u;
    uint32_t cow_root_override_capacity            = 0u;
    uint32_t cow_override_page_count               = 0u;
    uint32_t cow_override_page_capacity            = 0u;
    // Diagnostic separation between the bounded mutable suffix window and a
    // cumulative checkpoint destination. A checkpoint above the local maximum
    // is expected progress, not evidence of a runaway ordinary allocation.
    uint32_t cow_local_page_max_capacity           = 0u;
    uint32_t cow_device_page_ceiling               = 0u;
    uint32_t validation_dirty_root_word_count      = 0u;
    uint32_t validation_dirty_page_word_count      = 0u;
    uint32_t cow_override_capacity_grow_count      = 0u;
    uint32_t cow_growth_requested_page_capacity    = 0u;
    uint32_t cow_growth_selected_page_capacity     = 0u;
    uint64_t cow_growth_requested_peak_residency_bytes = 0u;
    uint64_t cow_growth_selected_peak_residency_bytes = 0u;
    uint64_t cow_growth_budget_headroom_bytes      = 0u;
    uint64_t cow_growth_peak_bytes_saved           = 0u;
    uint32_t initial_cow_requested_page_capacity   = 0u;
    uint32_t initial_cow_selected_page_capacity    = 0u;
    uint64_t initial_capacity_peak_bytes_saved     = 0u;
    uint64_t initial_capacity_budget_headroom_bytes = 0u;
    uint32_t cow_checkpoint_count                  = 0u;
    uint32_t cow_checkpoint_source_page_count      = 0u;
    uint32_t cow_checkpoint_live_page_count        = 0u;
    uint32_t cow_checkpoint_reclaimed_page_count   = 0u;
    uint32_t cow_checkpoint_page_capacity          = 0u;
    uint32_t cow_checkpoint_retry_floor            = 0u;
    uint64_t wire_base_segment_count                = 0u;
    uint32_t wire_compaction_count                  = 0u;
    uint32_t wire_compaction_removed_segment_count = 0u;
    uint32_t wire_compaction_removed_root_count    = 0u;
    uint64_t cow_override_bytes                    = 0u;
    uint64_t hierarchy_seed_copy_bytes             = 0u;
    uint64_t residency_budget_bytes                = 0u;
    uint32_t wire_segment_append_upload_call_count = 0u;
    uint32_t wire_root_append_upload_call_count    = 0u;
    uint32_t wire_full_upload_call_count           = 0u;
    uint64_t wire_upload_bytes                     = 0u;
    uint32_t wire_gpu_migration_call_count         = 0u;
    uint64_t wire_gpu_migration_bytes              = 0u;
    uint32_t history_node_gpu_migration_call_count = 0u;
    uint64_t history_node_gpu_migration_bytes      = 0u;
    uint64_t wire_rebase_gpu_copy_bytes            = 0u;
    uint32_t history_rebase_head_patch_count       = 0u;
    uint32_t history_cross_stroke_reset_patch_count = 0u;
    uint32_t history_head_patch_count              = 0u;
    uint32_t history_tail_patch_count              = 0u;
    uint32_t history_patch_upload_call_count       = 0u;
    uint32_t history_patch_dispatch_count          = 0u;
    uint32_t history_node_append_upload_call_count = 0u;
    uint32_t history_full_upload_call_count        = 0u;
    uint64_t history_patch_upload_bytes            = 0u;
    uint64_t history_index_build_us                = 0u;
    uint64_t history_index_upload_us               = 0u;
    uint64_t handoff_retained_scratch_bytes        = 0u;
    uint64_t scratch_growth_saved_bytes             = 0u;
    uint64_t scratch_compaction_before_bytes        = 0u;
    uint64_t scratch_compaction_after_bytes         = 0u;
    uint64_t scratch_compaction_reclaimed_bytes     = 0u;
    uint64_t checkpoint_retired_scratch_bytes       = 0u;
    uint64_t checkpoint_recovery_peak_bytes_saved   = 0u;
    uint64_t checkpoint_recovery_selected_peak_bytes = 0u;
    uint32_t scratch_exact_fit_count                = 0u;
    // Host timings are wall-clock time spent inside the GUI-thread calls. A
    // large dispatch_call_us with a small GPU duration identifies driver-side
    // blocking or resource hazards during command submission.
    uint64_t cpu_poll_call_us         = 0u;
    uint64_t cpu_poll_budget_reclaim_us = 0u;
    uint64_t cpu_poll_timer_queries_us = 0u;
    uint64_t cpu_poll_fence_us = 0u;
    uint64_t cpu_poll_receipt_read_us = 0u;
    uint64_t cpu_dispatch_call_us     = 0u;
    uint64_t cpu_gl_command_submit_us = 0u;
    // Diagnostic: failing reuse-slot packed value from control.reserved0.
    uint32_t diagnostic_slot          = 0u;
    bool     previous_ready_preserved = false;
    bool     history_head_preinitialized = false;
    bool     seeded_from_ready        = false;
    bool     resumed_inactive_ready   = false;
    bool     cloned_ready_seed        = false;
    bool     continuation_pending     = false;
    bool     sealed_private_drain     = false;
    bool     ready_prefix_published   = false;
    bool     cow_checkpoint_requested = false;
    bool     cow_checkpoint_published = false;
    bool     cow_checkpoint_exceeds_local_max = false;
    bool     cow_checkpoint_capacity_growth_requested = false;
    bool     checkpoint_wire_compaction_required = false;
    bool     work_cursor_continuation = false;
    bool     cow_checkpoint_no_progress = false;
    bool     cow_growth_admission_rejected = false;
    GpuPaintPersistentHierarchyWorkingAdmissionReason admission_reason =
        GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
    uint64_t host_required_nodes = 0u;
    uint64_t host_node_budget = 0u;
    bool     scratch_budget_exceeded = false;
    bool     residency_budget_exceeded = false;
    bool     scratch_growth_exact_fit = false;
    bool     cow_growth_budget_exact_fit = false;
    bool     initial_capacity_rebalanced = false;
    bool     checkpoint_residency_backpressure = false;
    bool     history_head_sparse_restore = false;
    bool     wire_compaction_applied = false;
};

// Dispatch only proves that a candidate and its completion fence were queued.
// Commit-complete READY may be claimed only after poll()/wait_latest() has
// validated and promoted that candidate. Keeping the evidence source explicit
// prevents a final, non-continuation dispatch report from being mistaken for a
// publication report at the synchronous LeftUp boundary.
enum class GpuPaintPersistentHierarchyWorkingCompletionEvidence : uint8_t {
    DispatchAccepted = 0u,
    PublicationObserved
};

inline bool
gpu_paint_persistent_hierarchy_working_report_confirms_ready_publication(
    GpuPaintPersistentHierarchyWorkingCompletionEvidence evidence,
    GpuPaintPersistentHierarchyWorkingRuntimeStatus status,
    const GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    return evidence ==
               GpuPaintPersistentHierarchyWorkingCompletionEvidence::
                   PublicationObserved &&
           report.status == status && report.update_serial != 0u &&
           (status ==
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success ||
            (status ==
                 GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused &&
             report.ready_prefix_published));
}

inline bool gpu_paint_persistent_hierarchy_working_report_confirms_exact_ready(
    GpuPaintPersistentHierarchyWorkingCompletionEvidence evidence,
    GpuPaintPersistentHierarchyWorkingRuntimeStatus status,
    const GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
    uint64_t expected_update_serial,
    uint32_t expected_segment_count,
    uint64_t expected_wire_base_segment_count,
    uint64_t expected_cumulative_segment_count)
{
    const bool expected_absolute_count_valid =
        expected_wire_base_segment_count <=
            std::numeric_limits<uint64_t>::max() - expected_segment_count &&
        expected_wire_base_segment_count + expected_segment_count ==
            expected_cumulative_segment_count;
    const bool reported_absolute_count_valid =
        report.wire_base_segment_count <=
            std::numeric_limits<uint64_t>::max() -
                report.applied_segment_count &&
        report.wire_base_segment_count + report.applied_segment_count ==
            expected_cumulative_segment_count;
    return gpu_paint_persistent_hierarchy_working_report_confirms_ready_publication(
               evidence, status, report) &&
           status ==
               GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success &&
           expected_update_serial != 0u && expected_segment_count != 0u &&
           expected_absolute_count_valid && reported_absolute_count_valid &&
           report.update_serial == expected_update_serial &&
           report.requested_segment_count == expected_segment_count &&
           report.applied_segment_count == expected_segment_count &&
           report.wire_base_segment_count ==
               expected_wire_base_segment_count &&
           !report.continuation_pending;
}

struct GpuPaintPersistentHierarchyContinuationSlice
{
    uint32_t base_segment_count      = 0u;
    uint32_t target_segment_count    = 0u;
    uint32_t requested_segment_count = 0u;
    bool     valid                   = false;
    bool     continuation_pending    = false;
};

struct GpuPaintPersistentHierarchyCowCheckpointPlan
{
    bool     request_checkpoint       = false;
    uint32_t checkpoint_page_capacity = 0u;
    GpuPaintPersistentHierarchyWorkingAdmissionReason reason =
        GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
};

// Scratch and total-residency pressure are both recoverable at an exact READY
// prefix. Unlike the older COW-growth-only planner, this deliberately does not
// require a larger rejected page capacity: root/history growth is sufficient.
// Zero live pages and even an empty overlay are legal: an exact READY prefix
// with no logical writes can still retire irrelevant wire/history records.
inline GpuPaintPersistentHierarchyCowCheckpointPlan
gpu_paint_plan_persistent_hierarchy_checkpoint_after_budget_pressure(
    GpuPaintPersistentHierarchyWorkingAdmissionReason reason,
    bool pressure_present,
    bool ready_publication_verified,
    uint32_t ready_applied_segment_count,
    uint32_t requested_segment_count,
    uint32_t ready_root_override_count,
    uint32_t ready_page_count,
    uint32_t ready_page_capacity,
    uint32_t minimum_checkpoint_page_capacity = 1u,
    bool previous_checkpoint_made_no_progress = false)
{
    GpuPaintPersistentHierarchyCowCheckpointPlan result;
    (void)ready_root_override_count;
    // A budget checkpoint owns an exact READY prefix, so its destination only
    // needs enough page slots for the source allocation cursor.  Unreachable
    // pages are removed by the checkpoint shader before publication.  Keeping
    // the old capacity here made residency checkpointing a logical no-op: the
    // page count went down while the two admitted buffer capacities did not.
    const uint32_t checkpoint_page_capacity = std::max(
        minimum_checkpoint_page_capacity, ready_page_count);
    const bool storage_capacity_progress =
        checkpoint_page_capacity < ready_page_capacity;
    if (!gpu_paint_persistent_hierarchy_streaming_pressure_reason(reason) ||
        !pressure_present || !ready_publication_verified ||
        ready_applied_segment_count == 0u ||
        ready_applied_segment_count > requested_segment_count ||
        minimum_checkpoint_page_capacity == 0u ||
        minimum_checkpoint_page_capacity > ready_page_capacity ||
        ready_page_capacity == 0u ||
        ready_page_count > ready_page_capacity ||
        // Do not re-run reachability GC against an unchanged READY image after
        // the preceding checkpoint found no dead pages. A first checkpoint is
        // always allowed; another one needs a fresh capacity transition (or a
        // host-wire rebase, which clears the no-progress latch separately).
        (previous_checkpoint_made_no_progress &&
         !storage_capacity_progress))
        return result;
    result.request_checkpoint = true;
    result.checkpoint_page_capacity = checkpoint_page_capacity;
    result.reason = reason;
    return result;
}

// A growing wire/history allocation that would cross the scratch budget is a
// recoverable pressure boundary when an exact READY prefix can be materialized.
// The bridge then compacts that prefix out of the retained wire before retrying
// the suffix. Pressure publication may compact the overlap down to its one-
// segment rebase anchor, so even a READY prefix inside the ordinary 64-segment
// amortization window can make host-wire and retained-scratch progress.
inline GpuPaintPersistentHierarchyCowCheckpointPlan
gpu_paint_plan_persistent_hierarchy_checkpoint_after_scratch_pressure(
    uint64_t planned_scratch_bytes,
    uint64_t scratch_budget_bytes,
    bool ready_publication_verified,
    uint32_t ready_applied_segment_count,
    uint32_t requested_segment_count,
    uint32_t ready_root_override_count,
    uint32_t ready_page_count,
    uint32_t ready_page_capacity)
{
    return gpu_paint_plan_persistent_hierarchy_checkpoint_after_budget_pressure(
        GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget,
        scratch_budget_bytes != 0u &&
            planned_scratch_bytes > scratch_budget_bytes,
        ready_publication_verified, ready_applied_segment_count,
        requested_segment_count, ready_root_override_count, ready_page_count,
        ready_page_capacity);
}

// A normal sliding suffix retains 64 READY segments to amortize rebuilds.  At a
// pressure checkpoint with no more than that overlap, retaining all 64 prevents
// the host wire from making any progress and can deadlock a one-segment retry.
// Keep one segment instead: the wire format and rebase proof require a nonempty
// suffix, while the materialized READY hierarchy already owns every older
// segment semantically.
inline uint32_t
gpu_paint_persistent_hierarchy_checkpoint_retained_segment_count(
    uint32_t ready_applied_segment_count)
{
    return ready_applied_segment_count <=
            kGpuPaintPersistentHierarchyWorkingWireRetainedReadySegments ?
        1u : kGpuPaintPersistentHierarchyWorkingWireRetainedReadySegments;
}

// Threshold compaction remains the steady-state path. A newly published
// checkpoint may compact below that threshold because it was requested by an
// admission boundary and already materializes an exact READY prefix.
inline bool gpu_paint_should_compact_persistent_hierarchy_working_wire(
    uint32_t retained_segment_count,
    uint32_t ready_applied_segment_count,
    bool checkpoint_published,
    uint32_t normal_retained_segments = kGpuPaintPersistentHierarchyWorkingWireRetainedReadySegments,
    uint32_t normal_threshold = kGpuPaintPersistentHierarchyWorkingWireCompactionThreshold)
{
    const uint32_t retained_ready_segments = checkpoint_published ?
        gpu_paint_persistent_hierarchy_checkpoint_retained_segment_count(
            ready_applied_segment_count) :
        normal_retained_segments;
    if (ready_applied_segment_count > retained_segment_count ||
        ready_applied_segment_count <= retained_ready_segments)
        return false;
    return checkpoint_published ||
           (retained_segment_count >= normal_threshold &&
            ready_applied_segment_count >= normal_threshold);
}

inline bool gpu_paint_checkpoint_requires_wire_compaction(
    uint32_t ready_applied_segment_count)
{
    return ready_applied_segment_count >
        gpu_paint_persistent_hierarchy_checkpoint_retained_segment_count(
            ready_applied_segment_count);
}

// Pressure recovery is planned against the exact retained READY prefix.  The
// immutable archive and a smaller rejected slice are independent evidence:
// checkpointing may retire wire history; reducing a slice may retire its old
// frontier demand.  These pure policies keep both decisions testable without GL.
inline bool gpu_paint_budget_pressure_checkpoint_has_progress(
    bool archive_already_materialized, uint32_t ready_applied_segment_count,
    GpuPaintWorkingOperation operation)
{
    // An empty child over an immutable archive has no pages left to reclaim.
    // Its one-slot scratch reserve is not recoverable parent capacity. Only a
    // removable wire prefix can make another pressure checkpoint useful.
    return !archive_already_materialized ||
        (gpu_paint_working_history_may_retire(operation) &&
         gpu_paint_checkpoint_requires_wire_compaction(ready_applied_segment_count));
}

// Scratch/history retain the complete uploaded prefix. Initial traversal
// visits only roots in the new slice; their record count bounds its deduplicated
// frontier without allocating a per-model or per-root workspace.
inline bool gpu_paint_working_new_slice_root_count(
    const GpuPaintPersistentHierarchyWorkingWire& wire, uint32_t applied, uint32_t target,
    uint32_t& out_count)
{
    out_count = 0u;
    if (applied >= target || target > wire.segments.size()) return false;
    const auto operation = static_cast<GpuPaintWorkingOperation>(wire.segments.front().operation);
    uint64_t count = 0u;
    for (uint32_t i = applied; i < target; ++i) {
        const auto& descriptor = wire.segments[i];
        if (descriptor.operation != wire.segments.front().operation ||
            descriptor.root_offset > wire.roots.size() ||
            descriptor.root_count > wire.roots.size() - descriptor.root_offset ||
            !gpu_paint_working_root_count_fits(operation, count, descriptor.root_count)) return false;
        count += descriptor.root_count;
    }
    out_count = static_cast<uint32_t>(count);
    return true;
}

// Zero preserves the current frontier preference.  A nonzero result is only a
// scheduling target: the next dispatch still admits the complete allocation peak.
inline uint32_t gpu_paint_reduced_slice_frontier_capacity(
    uint32_t previous_slice, uint32_t reduced_slice,
    uint32_t current_frontier, uint32_t preferred_frontier,
    uint32_t initial_root_count, uint64_t scratch_exact,
    uint64_t scratch_budget, uint64_t residency_exact,
    uint64_t residency_budget)
{
    // Overflow established a requirement for the rejected slice, not for
    // every smaller slice for the rest of this stroke. Retire that demand only
    // when the actual slice shrinks; an unchanged WORK cursor keeps its queues.
    if (reduced_slice == 0u || reduced_slice >= previous_slice ||
        current_frontier == 0u || preferred_frontier == 0u ||
        initial_root_count == 0u || initial_root_count > current_frontier)
        return 0u;
    constexpr uint64_t bytes_per_entry =
        2ull * sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
    const uint64_t current_bytes = uint64_t(current_frontier) * bytes_per_entry;
    if (scratch_exact < current_bytes || residency_exact < current_bytes)
        return 0u;
    const uint64_t fixed_scratch = scratch_exact - current_bytes;
    const uint64_t fixed_residency = residency_exact - current_bytes;
    if (scratch_budget <= fixed_scratch || residency_budget <= fixed_residency)
        return 0u;
    const uint64_t fit = std::min(
        (scratch_budget - fixed_scratch) / bytes_per_entry,
        (residency_budget - fixed_residency) / bytes_per_entry);
    if (fit < initial_root_count)
        return 0u;
    const uint64_t selected = std::min<uint64_t>(fit,
        std::max(preferred_frontier, initial_root_count));
    return selected < current_frontier ? uint32_t(selected) : 0u;
}

// WORK-only overflow is resumable when the shader retained a bounded nonempty
// queue. Errors or mixed FRONTIER/COW overflow invalidate that
// partial transaction and must follow their separate recovery paths.
inline bool gpu_paint_work_overflow_is_cursor_resumable(
    uint32_t error_flags,
    uint32_t overflow_flags,
    uint32_t retained_frontier_count,
    uint32_t frontier_capacity)
{
    return error_flags == 0u &&
           overflow_flags ==
               kGpuPaintPersistentHierarchyWorkingOverflowWork &&
           retained_frontier_count != 0u && frontier_capacity != 0u &&
           retained_frontier_count <= frontier_capacity;
}

// A COW overflow normally grows the inactive allocation. On very large meshes
// the next allocation shape may exceed the conservative Phase-0 + READY +
// CANDIDATE residency budget before any GL allocation is attempted. Preserve
// the newest exact READY prefix and compact it at its already-admitted capacity;
// the retained wire replays the rejected suffix afterwards. Do not repeat a
// checkpoint that already proved it cannot reclaim any pages.
inline GpuPaintPersistentHierarchyCowCheckpointPlan
gpu_paint_plan_persistent_hierarchy_cow_checkpoint_after_growth_rejection(
    bool ready_publication_verified,
    uint32_t ready_page_count,
    uint32_t ready_page_capacity,
    uint32_t rejected_growth_capacity,
    bool previous_checkpoint_made_no_progress)
{
    GpuPaintPersistentHierarchyCowCheckpointPlan result;
    if (!ready_publication_verified || ready_page_count == 0u ||
        ready_page_capacity == 0u ||
        ready_page_count > ready_page_capacity ||
        rejected_growth_capacity <= ready_page_capacity ||
        previous_checkpoint_made_no_progress)
        return result;
    result.request_checkpoint = true;
    result.checkpoint_page_capacity = ready_page_capacity;
    result.reason =
        GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget;
    return result;
}

// Pure planning helper shared by runtime code and CPU-only regression tests.
// Segment-prefix publication is exact because every later slice seeds from the
// preceding READY hierarchy and consumes only [base, target).  It deliberately
// leaves single-segment cell/history continuation to the shader-cursor path.
inline GpuPaintPersistentHierarchyContinuationSlice gpu_paint_plan_persistent_hierarchy_continuation_slice(uint32_t requested_segment_count,
                                                                                                           uint32_t base_segment_count,
                                                                                                           uint32_t max_segments_per_slice)
{
    GpuPaintPersistentHierarchyContinuationSlice result;
    result.requested_segment_count = requested_segment_count;
    result.base_segment_count      = base_segment_count;
    if (requested_segment_count == 0u || base_segment_count > requested_segment_count || max_segments_per_slice == 0u)
        return result;
    const uint32_t remaining    = requested_segment_count - base_segment_count;
    const uint32_t slice_count  = std::min(remaining, max_segments_per_slice);
    result.target_segment_count = base_segment_count + slice_count;
    result.valid                = slice_count != 0u;
    result.continuation_pending = result.target_segment_count < requested_segment_count;
    return result;
}

struct GpuPaintPagePinPrefixPlan {
    uint32_t segments = 0u;
    uint32_t probes = 0u;
};

// The caller has already rejected the full prefix. With one immutable archive
// and unchanged retained pins, required blocks are monotone as roots are added.
// Probe only this bounded dispatch prefix, never the whole archive. Admission
// still calls pin_roots with the selected prefix; this helper owns no pins.
template<class FitsPrefix>
GpuPaintPagePinPrefixPlan gpu_paint_plan_maximum_page_pin_prefix(
    uint32_t rejected_segments, const FitsPrefix& fits_prefix)
{
    GpuPaintPagePinPrefixPlan result;
    uint32_t rejected = rejected_segments;
    while (rejected > result.segments && rejected - result.segments > 1u) {
        const uint32_t candidate = result.segments + (rejected - result.segments) / 2u;
        ++result.probes;
        if (fits_prefix(candidate)) result.segments = candidate;
        else rejected = candidate;
    }
    return result;
}

// A publication rejection may carry several independent capacity signals.  Keep
// them split on the host even though the current shader ABI still multiplexes
// cell visits and segment/cell tests into OVERFLOW_WORK.  This is the public
// diagnostic contract used by drag status, LeftUp routing and CPU-only tests.
enum class GpuPaintPersistentHierarchyCapacityIssue : uint32_t {
    None             = 0u,
    Frontier         = 1u << 0u,
    CellVisits       = 1u << 1u,
    SegmentCellTests = 1u << 2u,
    CowRoot          = 1u << 3u,
    CowPages         = 1u << 4u,
    UnknownWork      = 1u << 6u,
    UnknownCow       = 1u << 7u
};

inline constexpr uint32_t gpu_paint_capacity_issue_bit(
    GpuPaintPersistentHierarchyCapacityIssue issue)
{
    return static_cast<uint32_t>(issue);
}

inline bool gpu_paint_capacity_issue_has(
    uint32_t flags, GpuPaintPersistentHierarchyCapacityIssue issue)
{
    return (flags & gpu_paint_capacity_issue_bit(issue)) != 0u;
}

struct GpuPaintPersistentHierarchyCapacityClassification {
    uint32_t issue_flags = 0u;
    // True only when the current runtime actually changed a resource before the
    // retry.  Replaying an unchanged WORK/FRONTIER budget is deterministic, not
    // transient.
    bool retryable_after_capacity_growth = false;
    bool requires_continuation = false;
    bool requires_checkpoint = false;
    bool hard_error = false;
};

inline GpuPaintPersistentHierarchyCapacityClassification
gpu_paint_classify_persistent_hierarchy_capacity(
    const GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options)
{
    GpuPaintPersistentHierarchyCapacityClassification result;
    result.hard_error = report.error_flags != 0u;

    if ((report.overflow_flags &
         kGpuPaintPersistentHierarchyWorkingOverflowFrontier) != 0u)
        result.issue_flags |= gpu_paint_capacity_issue_bit(
            GpuPaintPersistentHierarchyCapacityIssue::Frontier);

    if ((report.overflow_flags &
         kGpuPaintPersistentHierarchyWorkingOverflowWork) != 0u) {
        bool classified = false;
        if (options.max_cell_visits != 0u &&
            report.visited_cell_count >= options.max_cell_visits) {
            result.issue_flags |= gpu_paint_capacity_issue_bit(
                GpuPaintPersistentHierarchyCapacityIssue::CellVisits);
            classified = true;
        }
        if (options.max_segment_cell_tests != 0u &&
            report.segment_cell_test_count >= options.max_segment_cell_tests) {
            result.issue_flags |= gpu_paint_capacity_issue_bit(
                GpuPaintPersistentHierarchyCapacityIssue::SegmentCellTests);
            classified = true;
        }
        if (!classified)
            result.issue_flags |= gpu_paint_capacity_issue_bit(
                GpuPaintPersistentHierarchyCapacityIssue::UnknownWork);
    }

    if ((report.overflow_flags &
         kGpuPaintPersistentHierarchyWorkingOverflowCowOverride) != 0u) {
        bool classified = false;
        if (report.cow_root_override_capacity != 0u &&
            // ensure_root_override reserves with atomicAdd before checking the
            // bound, so only count > capacity proves a root-directory failure.
            // Equality is a valid completely occupied directory and commonly
            // accompanies an unrelated page-pool overflow.
            report.cow_root_override_count >
                report.cow_root_override_capacity) {
            result.issue_flags |= gpu_paint_capacity_issue_bit(
                GpuPaintPersistentHierarchyCapacityIssue::CowRoot);
            classified = true;
        }
        if (report.cow_override_page_capacity != 0u &&
            report.cow_override_page_count >=
                report.cow_override_page_capacity) {
            result.issue_flags |= gpu_paint_capacity_issue_bit(
                GpuPaintPersistentHierarchyCapacityIssue::CowPages);
            classified = true;
        }
        if (!classified)
            result.issue_flags |= gpu_paint_capacity_issue_bit(
                GpuPaintPersistentHierarchyCapacityIssue::UnknownCow);
    }

    const uint32_t continuation_issues =
        gpu_paint_capacity_issue_bit(
            GpuPaintPersistentHierarchyCapacityIssue::Frontier) |
        gpu_paint_capacity_issue_bit(
            GpuPaintPersistentHierarchyCapacityIssue::CellVisits) |
        gpu_paint_capacity_issue_bit(
            GpuPaintPersistentHierarchyCapacityIssue::SegmentCellTests) |
        gpu_paint_capacity_issue_bit(
            GpuPaintPersistentHierarchyCapacityIssue::UnknownWork);
    result.requires_continuation =
        (result.issue_flags & continuation_issues) != 0u;

    const uint32_t cow_pages = gpu_paint_capacity_issue_bit(
        GpuPaintPersistentHierarchyCapacityIssue::CowPages);
    result.retryable_after_capacity_growth =
        !result.hard_error && result.issue_flags == cow_pages &&
        report.cow_override_capacity_grow_count != 0u;
    result.requires_checkpoint =
        !result.hard_error && result.issue_flags == cow_pages &&
        report.cow_checkpoint_requested;
    return result;
}

// A rejected Page-native slice cannot recover space by shrinking once its
// COW pages reach the hard ceiling. A verified, nonempty READY prefix provides
// real checkpoint progress; an empty archived child or suspended WORK does not.
inline bool gpu_paint_should_checkpoint_full_cow_window_before_slice_reduction(
    const GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
    bool page_native_fast_path, bool checkpoint_candidate, bool checkpoint_no_progress,
    const GpuPaintPersistentHierarchyWorkingGlSet& ready, uint32_t hard_page_max)
{
    return page_native_fast_path && !checkpoint_candidate && !checkpoint_no_progress &&
        report.error_flags == 0u && report.overflow_flags ==
            kGpuPaintPersistentHierarchyWorkingOverflowCowOverride &&
        hard_page_max != 0u && report.cow_override_page_capacity >= hard_page_max &&
        report.cow_override_page_count >= report.cow_override_page_capacity &&
        report.cow_root_override_capacity != 0u &&
        report.cow_root_override_count <= report.cow_root_override_capacity &&
        ready.publication_verified && ready.applied_segment_count != 0u &&
        ready.cow_override_page_count != 0u && !ready.dispatch_pending &&
        !ready.work_continuation_pending;
}

inline bool gpu_paint_should_reduce_persistent_hierarchy_segment_slice(
    uint32_t error_flags,
    uint32_t overflow_flags,
    uint32_t slice_segment_count)
{
    // The runtime must route a pure COW overflow from a full, non-growable
    // Page-native window to checkpoint before calling this generic reducer.
    // Halving a slice cannot create free pages in an already exhausted window.
    const uint32_t reducible_overflow =
        kGpuPaintPersistentHierarchyWorkingOverflowFrontier |
        kGpuPaintPersistentHierarchyWorkingOverflowWork |
        kGpuPaintPersistentHierarchyWorkingOverflowCowOverride;
    const bool hierarchy_capacity_only =
        error_flags == 0u &&
        overflow_flags != 0u &&
        (overflow_flags & ~reducible_overflow) == 0u;
    return hierarchy_capacity_only &&
           slice_segment_count > 1u;
}

// Admission can fail before the shader has a chance to report WORK/COW
// overflow.  Once checkpointing and an affordable allocation shape have both
// been exhausted, halving a multi-segment slice is still recoverable when the
// runtime also retires its oversized scratch allocation. Its root/history
// requirement is then recomputed from a smaller immutable prefix on the next
// dispatch.
inline uint32_t
gpu_paint_reduce_persistent_hierarchy_segment_slice_after_budget_pressure(
    GpuPaintPersistentHierarchyWorkingAdmissionReason reason,
    uint32_t slice_segment_count)
{
    if (!gpu_paint_persistent_hierarchy_streaming_pressure_reason(reason) ||
        slice_segment_count <= 1u)
        return 0u;
    return std::max<uint32_t>(1u, slice_segment_count / 2u);
}

// A one-segment retry cannot be sliced again, but it may still be rejected only
// because an older amortized scratch allocation remains resident. Releasing a
// nonempty scratch set is a one-shot state change; with no resident allocation
// the same request must not pause again.
inline bool
gpu_paint_should_release_persistent_hierarchy_scratch_high_water(
    GpuPaintPersistentHierarchyWorkingAdmissionReason reason,
    bool scratch_allocation_resident)
{
    return gpu_paint_persistent_hierarchy_streaming_pressure_reason(reason) &&
           scratch_allocation_resident;
}

enum class GpuPaintCanonicalPageReceiptShadowStatus : uint8_t {
    Unavailable = 0,
    Pending,
    Match,
    Mismatch,
    Cancelled,
    Rejected,
    NoChange,
    // Exact candidate; only its raw Undo predecessor exceeds retention budget.
    // Keep the receipt private while the owner prepares verified cold history.
    HistoryPreparationRequired
};

struct GpuPaintCanonicalPageReceiptShadowReport {
    GpuPaintCanonicalPageReceiptShadowStatus status =
        GpuPaintCanonicalPageReceiptShadowStatus::Unavailable;
    uint64_t working_update_serial = 0u;
    uint64_t target_commit_revision = 0u;
    uint32_t changed_root_count = 0u;
    uint64_t changed_root_manifest_hash = 0u;
    uint32_t first_mismatch_facet = UINT32_MAX;
    bool prepublication_candidate = false;
    bool compatibility_identity_available = false;
    SurfacePaintSparseStructuralIdentity target_identity;
    GpuPaintPageSemanticIdentityV2 target_page_identity;
    // Prepared off-thread but not yet installed in the canonical owner.
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> target_page_receipt;
};

// Allocates Page COW sets, dirty bitmaps, ABI placeholders, and fixed-size
// scratch before pointer sampling. Requires an available Page baseline and
// publishes no renderer-visible state; ordinary Page dispatch may retry later.
GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_prewarm(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    uint32_t root_count,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report,
    uint64_t phase0_owner_resident_bytes = 0u);

// Prepares an independent canonical archive parent and empty Page edit epoch.
// Pending and all failures preserve the previous runtime/READY. Only a verified
// metadata fence swaps the complete private runtime into this owner. The source
// facade stays alive through a shared owner; its GPU cache is never aliased as
// mutable working cache. external bytes exclude both runtime's previous source
// owner and the new facade, which are accounted for internally.
// Page semantic identity is the mandatory lineage proof. Structural identity
// is optional compatibility metadata and is never synthesized for a Page-native
// value.
GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_begin_from_paged_store(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    std::shared_ptr<GpuPaintPagedStoreResidency> source,
    const GpuPaintPageSemanticIdentityV2& page_identity,
    const SurfacePaintSparseStructuralIdentity& compatibility_identity,
    bool compatibility_identity_available,
    uint64_t mesh_revision, uint64_t domain_revision,
    uint64_t base_commit_revision, uint64_t stroke_id,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    GLuint working_program,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report,
    uint64_t external_resident_bytes = 0u);

// GL-owner thread only. Borrow the already charged, immutable stroke-start
// residency for display composition. Publishing a successor must not change
// the baseline under accepted Pending input. Never publishes or polls a task.
std::shared_ptr<GpuPaintPagedStoreResidency>
gpu_paint_persistent_hierarchy_working_source_residency(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime);

// Cancels only an unpublished seed attempt, preserving the old READY/handoff.
bool gpu_paint_persistent_hierarchy_working_cancel_paged_store_begin(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime);

// Advances CANDIDATE from its own append-compatible sparse override. A rolling
// checkpoint may replace the cumulative host history with a bounded suffix;
// READY retains the materialized Page prefix and dirty evidence.
// The function enqueues work and a fence but never waits
// or reads GPU output. Busy means the preceding candidate is still in flight;
// callers retain and retry the exact latest suffix.
GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_dispatch(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    GLuint working_program,
    uint64_t update_serial,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report);

// Ordinary wire maintenance must not invalidate an admitted archive prefix.
// Pressure-driven compaction and the post-checkpoint rebase remain available.
bool gpu_paint_persistent_hierarchy_defer_archive_wire_compaction(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime);

// Rebases READY/inactive set bookkeeping from old_wire to compacted_wire after
// the bridge has transactionally rebuilt a materialized prefix as a suffix.
// No hierarchy bytes are changed. The live wire/history suffix is
// compacted into a new chunked append epoch with GPU-to-GPU copies; the next
// dispatch relocates copied indices and applies sparse facet-head patches before
// any hierarchy work. This avoids a checkpoint-triggered full CPU upload.
GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& old_wire,
    const GpuPaintPersistentHierarchyWorkingWire& compacted_wire,
    uint32_t removed_segment_count,
    uint32_t removed_root_count,
    uint64_t latest_update_serial,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report);

// Performs one zero-timeout fence poll.  A signaled READY header atomically swaps
// CANDIDATE into READY; a failed header discards CANDIDATE.  Pending performs no
// buffer readback.  The fixed header/control reads occur only after the fence.
GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_poll(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report);

// Waits at most timeout_nanoseconds for the newest in-flight candidate and
// applies the same fixed-header/control publication validation as the
// zero-timeout poll.  It is permitted only at the already-synchronous LeftUp
// commit boundary; the drag hot path must continue using poll().
GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_wait_latest(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    uint64_t timeout_nanoseconds,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report);

// The detached worker derives the exact target identity from the immutable
// Page baseline and verified terminal archive. It prepares a Page receipt
// without touching GL objects, the live Model, or triangle selectors.
bool gpu_paint_persistent_hierarchy_working_begin_page_receipt_candidate(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const SurfacePaintRevision& target_revision,
    uint32_t root_count,
    SurfacePaintState default_state,
    uint64_t expected_working_update_serial,
    GpuPaintCanonicalPageAuthorityOperation authority_operation,
    std::shared_ptr<GpuPaintCanonicalStoreOwner> shadow_owner);

GpuPaintCanonicalPageReceiptShadowStatus
gpu_paint_persistent_hierarchy_working_page_receipt_shadow_status(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintCanonicalPageReceiptShadowReport& out_report);

// Called after accepted height input is sealed. Validates the Page wire
// identity and arms private continuation drain without publishing authority.
bool gpu_paint_persistent_hierarchy_working_freeze_height_input(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire);

// Seal already-registered final Brush input. In-flight work may finish, but
// neither appends nor wire replacement are accepted after this exact seal.
bool gpu_paint_persistent_hierarchy_working_freeze_brush_input(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire);

// Consume accepted mutable input after full validation. The caller relinquishes
// mutable aliases. On allocation failure the wire stays intact and the existing
// fully validating seal remains usable; no input or previous painting is lost.
bool gpu_paint_persistent_hierarchy_working_freeze_brush_input(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingWire& wire,
    std::shared_ptr<const GpuPaintPersistentHierarchyWorkingWire>& out_owner);

// Owned GL allocations only; excludes the borrowed Phase-0 owner.
uint64_t gpu_paint_persistent_hierarchy_working_owned_resident_bytes(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime);

// Shares the exact sealed terminal archive cache with a private Page-residency
// candidate. This is an owner-thread, allocation-free proof/read operation;
// the working runtime remains a valid owner until its ordinary handoff/release.
// A mismatch returns null and the residency may use its legacy rebuild path.
std::shared_ptr<GpuPaintWorkingPageCache>
gpu_paint_persistent_hierarchy_working_share_terminal_page_cache(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    uint64_t expected_update_serial,
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& expected_archive)
    noexcept;

GpuPaintPersistentHierarchyGlView gpu_paint_persistent_hierarchy_working_view(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime);

// Returns the most recent publication-verified READY image even when a newer
// wire is already in flight. This is the drag-time real-time fallback: the
// previous READY image keeps the same sparse precision, so the renderer never
// drops back to the coarse legacy or CPU selector view while a new candidate is
// still computing.
GpuPaintPersistentHierarchyGlView
gpu_paint_persistent_hierarchy_working_last_ready_view(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime);

// Read-only physical WORK receipt observation. This neither polls nor publishes
// READY. Buffer names are borrowed only until the next owner-thread mutation;
// diagnostics may read them, but must not write through them or retain them.
struct GpuPaintPersistentHierarchyWorkingContinuationObservation {
    GLuint frontier_ssbo = 0u;
    uint32_t frontier_count = 0u;
    uint32_t frontier_capacity = 0u;
    uint64_t physical_runtime_incarnation = 0u;
    uint64_t physical_receipt_serial = 0u;
    uint64_t physical_update_serial = 0u;
    uint64_t physical_complete_wire_hash = 0u;
    uint64_t physical_wire_base_segment_count = 0u;
    uint64_t stroke_id = 0u;
    uint64_t main_update_serial = 0u;
    uint64_t main_complete_wire_hash = 0u;
    uint64_t main_wire_base_segment_count = 0u;
    bool private_replay = false;
};

// GL owner thread only, allocation-free, and false until a matched WORK-only
// receipt has joined its fence. A private replay exposes its captured full-wire
// identity separately from the real accepted suffix; no publication flags change.
bool gpu_paint_persistent_hierarchy_working_observe_continuation(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingContinuationObservation& out_observation) noexcept;

bool gpu_paint_persistent_hierarchy_working_release(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime);

// Owner-thread scheduling hint only; never queries GL or publishes authority.
GpuPaintProgressWait gpu_paint_persistent_hierarchy_working_wait_kind(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintPersistentHierarchyWorkingRuntime_hpp_
