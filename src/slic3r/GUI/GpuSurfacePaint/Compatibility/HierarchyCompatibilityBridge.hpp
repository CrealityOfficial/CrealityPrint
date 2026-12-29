#ifndef slic3r_GUI_GpuPaintHierarchyCompatibilityBridge_hpp_
#define slic3r_GUI_GpuPaintHierarchyCompatibilityBridge_hpp_

// P4H-W4 owner-thread compatibility publication boundary.
//
// The sparse structural Store is the only accepted source. prepare() converts
// its canonical hierarchy into a budgeted compatibility plan and exact selector
// payload, then seals an immutable publication receipt. The production commit
// path performs this work on a detached worker over moved/shared immutable
// inputs; no live GUI selector, FacetsAnnotation, Model, undo object, or GL
// allocation is touched during preparation.
//
// publish() revalidates Store/mesh identities, frozen topology, and the sealed
// receipt before no-throw moves update FacetsAnnotation and the owner record.
// Optional whole-value revalidation remains available as a diagnostic switch.
// A failed or stale candidate therefore leaves the legacy annotation intact.
// GPU page slots, allocator generations, physical rotations, GL names, and
// fences are deliberately absent from every candidate and retained record.

#include "../Policy/HierarchyRollout.hpp"
#include "../Authority/CanonicalStoreValue.hpp"

#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintBackgroundWork.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"

#include <cstddef>
#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace Slic3r {

class FacetsAnnotation;
class SurfacePaintFacetTopology;
class TriangleMesh;
class ModelVolume;

namespace GUI {

using Slic3r::FacetsAnnotation;

class GpuPaintAuthorityProjectRegistry;
struct GpuPaintAuthorityModelVolumeKey;
struct GpuPaintAuthorityProjectReport;


inline constexpr uint32_t kGpuPaintHierarchyCompatibilityBridgeVersion   = 1u;
inline constexpr uint32_t kGpuPaintHierarchyCompatibilityMeshHashVersion = 1u;

// Base policy for one private canonical plan. Direct synchronous adapters use
// it as a hard bound. gpu_paint_start_hierarchy_compatibility_materialization()
// instead treats it as a process-quota prediction and may raise both its claim
// and this generation's hard byte limit from O(1) Store/topology metadata,
// physical-memory headroom, and the same model's prior exact accounting. The
// hard limit never exceeds the acquired process policy, so an underestimated
// base budget cannot cause unbounded allocation or automatic rebuild churn.
SurfacePaintCompatibilityBudget gpu_paint_hierarchy_compatibility_default_budget();

// Conservative synchronous one-pass ceiling for normal exact compatibility
// producers. Detached commit/save/slice workers may receive a larger bounded
// byte ceiling only through physical-headroom admission and the process-wide
// in-flight quota. Quota waiting and bounded prediction headroom are worker-only
// and therefore never block an owner/GUI-thread adapter.
SurfacePaintCompatibilityBudget gpu_paint_hierarchy_compatibility_consumer_budget();

enum class GpuPaintHierarchyCompatibilityConsumer : uint8_t { Save = 0, Slice = 1 };

enum class GpuPaintHierarchyCompatibilityAdmission : uint8_t {
    NotApplicable = 0,
    Ready,
    Deferred,
    Rejected
};

enum class GpuPaintHierarchyCompatibilityStatus : uint8_t {
    Prepared = 0,
    Published,
    Cancelled,
    InvalidInput,
    WrongThread,
    RolloutStageRejected,
    PendingWork,
    StoreUnpublished,
    RevisionMismatch,
    StoreIdentityMismatch,
    MeshInvalid,
    MeshMismatch,
    BudgetExceeded,
    MaterializationRejected,
    SelectorRoundTripMismatch,
    CandidateNotReady,
    CandidateStale,
    AnnotationMismatch,
    BarrierUnavailable
};

// CandidateStale is intentionally fail-closed, but the publication boundary
// has several independent freshness guards. Keeping the first failed guard in
// the report makes a production trace actionable without enabling the costly
// full compatibility verifier.
enum class GpuPaintHierarchyCompatibilityStaleReason : uint8_t {
    None = 0,
    LiveSelectorShapeMismatch,
    TopologyMismatch,
    PreparedReceiptMismatch,
    PreviousPublicationMismatch,
    LiveAnnotationMismatch,
    DiagnosticRevalidationMismatch,
    UnexpectedException
};

enum class GpuPaintHierarchyCompatibilityPrewarmStatus : uint8_t {
    Idle = 0,
    Running,
    Ready,
    Failed
};

struct GpuPaintHierarchyCompatibilityMaterializationSnapshot;
struct GpuPaintHierarchyCompatibilityProducerLane;

// Opaque observation of the single-producer lane for one stable volume/mesh
// identity. It deliberately exposes no mutex: owner-thread coordinators may
// only poll and defer, never wait for or execute model-sized work inline.
enum class GpuPaintHierarchyCompatibilityLaneStatus : uint8_t {
    Invalid = 0,
    Busy,
    Idle
};

class GpuPaintHierarchyCompatibilityLaneTicket
{
public:
    void reset() noexcept;
    bool valid() const noexcept { return m_lane != nullptr; }
    uint64_t volume_id() const noexcept { return m_volume_id; }
    uint64_t mesh_hash() const noexcept { return m_mesh_hash; }

private:
    std::shared_ptr<GpuPaintHierarchyCompatibilityProducerLane> m_lane;
    uint64_t m_volume_id = std::numeric_limits<uint64_t>::max();
    uint64_t m_mesh_hash = 0u;

    friend bool gpu_paint_capture_hierarchy_compatibility_lane(
        uint64_t, uint64_t, GpuPaintHierarchyCompatibilityLaneTicket&) noexcept;
    friend GpuPaintHierarchyCompatibilityLaneStatus
    gpu_paint_poll_hierarchy_compatibility_lane(
        const GpuPaintHierarchyCompatibilityLaneTicket&) noexcept;
};

struct GpuPaintHierarchyCompatibilityPrewarmSnapshot
{
    GpuPaintHierarchyCompatibilityPrewarmStatus status =
        GpuPaintHierarchyCompatibilityPrewarmStatus::Idle;
    SurfacePaintCompatibilityResult result =
        SurfacePaintCompatibilityResult::InvalidInput;
    uint64_t volume_id = std::numeric_limits<uint64_t>::max();
    uint64_t mesh_hash = 0u;
    uint64_t mesh_revision = 0u;
    uint32_t facet_count = 0u;
    uint64_t topology_us = 0u;
    uint64_t canonical_us = 0u;
    uint64_t total_us = 0u;
    std::shared_ptr<const SurfacePaintCompatibilityTopology> topology;
    std::shared_ptr<const SurfacePaintCanonicalCompatibilityTopology>
        canonical_topology;
};

// Move-only handle to one detached, immutable CPU prewarm. The worker owns the
// frozen facet topology through shared_ptr and never touches Model, GL, Store,
// the compatibility owner, or live selectors. reset() cooperatively cancels
// without waiting; the worker keeps its private State and keyed lane alive
// until it reaches a terminal status.
class GpuPaintHierarchyCompatibilityPrewarmTask
{
public:
    struct State;

    GpuPaintHierarchyCompatibilityPrewarmTask() = default;
    ~GpuPaintHierarchyCompatibilityPrewarmTask();
    GpuPaintHierarchyCompatibilityPrewarmTask(
        GpuPaintHierarchyCompatibilityPrewarmTask&& other) noexcept;
    GpuPaintHierarchyCompatibilityPrewarmTask& operator=(
        GpuPaintHierarchyCompatibilityPrewarmTask&& other) noexcept;
    GpuPaintHierarchyCompatibilityPrewarmTask(
        const GpuPaintHierarchyCompatibilityPrewarmTask&) = delete;
    GpuPaintHierarchyCompatibilityPrewarmTask& operator=(
        const GpuPaintHierarchyCompatibilityPrewarmTask&) = delete;

    void reset() noexcept;
    void request_cancel() noexcept;
    // Install a non-blocking owner notification for terminal worker status.
    // The callback is invoked from the worker thread and must only schedule
    // owner-thread work. It is retained by the detached State, so callers may
    // replace or clear their task handle without joining the worker.
    void set_completion_callback(std::function<void()> callback) noexcept;
    bool valid() const { return m_state != nullptr; }

private:
    std::shared_ptr<State> m_state;
    std::shared_ptr<GpuPaintHierarchyCompatibilityProducerLane> m_worker_lane;

    friend struct GpuPaintPageCompatibilityAccess;

    friend bool gpu_paint_start_hierarchy_compatibility_prewarm(
        GpuPaintHierarchyCompatibilityPrewarmTask&,
        uint64_t, std::shared_ptr<const SurfacePaintFacetTopology>, uint32_t,
        uint64_t, uint64_t);
    friend GpuPaintHierarchyCompatibilityPrewarmStatus
    gpu_paint_poll_hierarchy_compatibility_prewarm(
        const GpuPaintHierarchyCompatibilityPrewarmTask&,
        GpuPaintHierarchyCompatibilityPrewarmSnapshot&);
};

// Move-only handle to one detached, per-Store-revision compatibility build.
// The worker owns an immutable structural Store view, a canonical hierarchy
// snapshot, and shared frozen topology. It never borrows Model, TriangleMesh,
// live selector, or GL state. Starting a newer task simply drops the handle to
// the older result; the detached worker then retires its private state when it
// finishes, which gives the GUI a non-blocking latest-revision-wins policy.
class GpuPaintHierarchyCompatibilityMaterializationTask
{
public:
    struct State;

    GpuPaintHierarchyCompatibilityMaterializationTask() = default;
    ~GpuPaintHierarchyCompatibilityMaterializationTask();
    GpuPaintHierarchyCompatibilityMaterializationTask(
        GpuPaintHierarchyCompatibilityMaterializationTask&& other) noexcept;
    GpuPaintHierarchyCompatibilityMaterializationTask& operator=(
        GpuPaintHierarchyCompatibilityMaterializationTask&& other) noexcept;
    GpuPaintHierarchyCompatibilityMaterializationTask(
        const GpuPaintHierarchyCompatibilityMaterializationTask&) = delete;
    GpuPaintHierarchyCompatibilityMaterializationTask& operator=(
        const GpuPaintHierarchyCompatibilityMaterializationTask&) = delete;

    void reset();
    // Non-blocking supersession used by Undo/Redo. Keeping the State handle
    // allows the owner thread to poll until the worker has released its keyed
    // lane; reset() may then retire the terminal result without ever waiting.
    void request_cancel() noexcept;
    // Install a non-blocking owner notification for terminal worker status.
    // The callback is invoked from the worker thread and must only schedule
    // owner-thread work.
    void set_completion_callback(std::function<void()> callback) noexcept;
    bool valid() const { return m_state != nullptr; }

private:
    std::shared_ptr<State> m_state;
    // reset() cancels only the current generation. This strong reference also
    // keeps the process-level volume/mesh lane alive; a replacement task can
    // reacquire that same lane even across a Phase-1 resource rebuild.
    std::shared_ptr<GpuPaintHierarchyCompatibilityProducerLane> m_worker_lane;

    friend struct GpuPaintPageCompatibilityAccess;

    friend bool gpu_paint_start_hierarchy_compatibility_materialization(
        GpuPaintHierarchyCompatibilityMaterializationTask&,
        const class GpuPaintHierarchyCompatibilityOwner&,
        const SurfacePaintSparseStructuralStore&,
        std::optional<SurfacePaintHierarchySnapshot>,
        const struct GpuPaintHierarchyCompatibilityPrepareRequest&);
    friend GpuPaintHierarchyCompatibilityPrewarmStatus
    gpu_paint_poll_hierarchy_compatibility_materialization(
        const GpuPaintHierarchyCompatibilityMaterializationTask&,
        struct GpuPaintHierarchyCompatibilityMaterializationSnapshot&);
    friend GpuPaintHierarchyCompatibilityPrewarmStatus
    gpu_paint_take_hierarchy_compatibility_materialization(
        GpuPaintHierarchyCompatibilityMaterializationTask&,
        std::unique_ptr<class GpuPaintHierarchyCompatibilityCandidate>&,
        struct GpuPaintHierarchyCompatibilityReport&, uint64_t&);
};

// Immutable identity observation for a detached materialization task. Running
// deliberately exposes no candidate payload, but it does expose the target
// tuple so a GUI consumer can prove that the exact Store revision already has
// a producer and defer instead of starting a duplicate whole-model build.
struct GpuPaintHierarchyCompatibilityMaterializationSnapshot
{
    GpuPaintHierarchyCompatibilityPrewarmStatus status =
        GpuPaintHierarchyCompatibilityPrewarmStatus::Idle;
    uint64_t                             volume_id =
        std::numeric_limits<uint64_t>::max();
    SurfacePaintRevision                 revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    uint64_t                             mesh_hash = 0u;
    // O(1) identity of the legacy annotation from which this detached
    // projection started. History/reload reconciliation may defer only while
    // the live Model still exposes this exact baseline; Undo/Redo or another
    // annotation mutation changes the timestamp and must not be swallowed as
    // an ordinary commit-time notification.
    uint64_t                             source_annotation_timestamp = 0u;
    // Hard one-pass ceiling actually used by the detached materializer. Its
    // byte dimension is coupled to the process-quota lease selected for this
    // generation; consumers must not interpret terminal BudgetExceeded as
    // permission to repeat the same revision under the smaller caller budget.
    SurfacePaintCompatibilityBudget      budget;
    // Largest budget to which a later generation may promote under the
    // policy/availability decision captured when this task started. Count
    // dimensions use the stable consumer ceiling; the byte dimension uses the
    // promotion ceiling admitted by the then-current availability snapshot.
    // BudgetExceeded is deterministic only when exact required usage exceeds
    // this value. Otherwise the learned high-water mark may enlarge a retry.
    SurfacePaintCompatibilityBudget      retry_ceiling;
    // Current available-memory telemetry (including unavailable telemetry)
    // kept this generation below the stable adaptive byte policy. Retry uses
    // retry_ceiling; deterministic negative caching must additionally treat a
    // byte-only miss under this transient ceiling as retryable.
    bool budget_limited_by_availability = false;
};

const char* gpu_paint_hierarchy_compatibility_status_name(GpuPaintHierarchyCompatibilityStatus status);
const char* gpu_paint_hierarchy_compatibility_stale_reason_name(
    GpuPaintHierarchyCompatibilityStaleReason reason);

// Stable field-wise hash of source vertices and source triangle indices. The
// hash excludes TriangleMesh container capacity, repair diagnostics, pointer
// addresses, and every runtime/GPU field. Invalid indices or non-finite vertex
// coordinates return false and leave out_hash unchanged.
bool gpu_paint_hierarchy_compatibility_mesh_hash(const TriangleMesh& mesh, uint64_t& out_hash);

// Converts one already-frozen indexed mesh/topology pair into the complete
// three-half-edge compatibility topology consumed by sparse authority. The
// pair must describe the same source indices: ordinary boundary edges are
// retained explicitly, while non-manifold/degenerate/duplicate/opposite faces,
// non-reciprocal links, or endpoint/orientation disagreement fail closed.
// Failure leaves out_topology unchanged.
SurfacePaintCompatibilityResult gpu_paint_build_hierarchy_compatibility_topology(
    const TriangleMesh&                  mesh,
    const SurfacePaintFacetTopology&     facet_topology,
    SurfacePaintCompatibilityTopology&   out_topology);

// Trusted Phase-1 fast path. facet_topology was built from the same validated
// mesh revision whose stable hash keys the prewarm task, so no raw TriangleMesh
// lifetime is borrowed by the worker. The frozen topology still undergoes full
// reciprocal/flag validation before publication.
SurfacePaintCompatibilityResult
gpu_paint_build_hierarchy_compatibility_topology_from_frozen(
    uint32_t facet_count, const SurfacePaintFacetTopology& facet_topology,
    SurfacePaintCompatibilityTopology& out_topology);

bool gpu_paint_start_hierarchy_compatibility_prewarm(
    GpuPaintHierarchyCompatibilityPrewarmTask& task,
    uint64_t volume_id,
    std::shared_ptr<const SurfacePaintFacetTopology> facet_topology,
    uint32_t facet_count, uint64_t mesh_hash, uint64_t mesh_revision);

GpuPaintHierarchyCompatibilityPrewarmStatus
gpu_paint_poll_hierarchy_compatibility_prewarm(
    const GpuPaintHierarchyCompatibilityPrewarmTask& task,
    GpuPaintHierarchyCompatibilityPrewarmSnapshot& out_snapshot);

// Captures and polls the same keyed lane used by topology prewarm, exact
// materialization and synchronous compatibility consumers. A Busy ticket is a
// scheduling state only: callers retain structural authority and retry after a
// later frame instead of launching another GUI-thread producer.
bool gpu_paint_capture_hierarchy_compatibility_lane(
    uint64_t volume_id, uint64_t mesh_hash,
    GpuPaintHierarchyCompatibilityLaneTicket& out_ticket) noexcept;

GpuPaintHierarchyCompatibilityLaneStatus
gpu_paint_poll_hierarchy_compatibility_lane(
    const GpuPaintHierarchyCompatibilityLaneTicket& ticket) noexcept;

// Shared with speculative admission; disabling streamed conversion keeps the
// original mandatory consumer path and its separate budget intact.
bool gpu_paint_streamed_compatibility_enabled() noexcept;

// Caller-copied publication identity. The expected identity makes accidental
// use of a seeded/private Store, an old undo revision, or a replacement mesh a
// prepublication failure instead of silently materializing the wrong value.
struct GpuPaintHierarchyCompatibilityPrepareRequest
{
    uint32_t                             bridge_version = kGpuPaintHierarchyCompatibilityBridgeVersion;
    GpuPaintHierarchyRolloutStage        rollout_stage  = GpuPaintHierarchyRolloutStage::Disabled;
    uint64_t                             volume_id      = std::numeric_limits<uint64_t>::max();
    SurfacePaintRevision                 revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    uint64_t                             mesh_hash                  = 0u;
    // Detached producers copy this scalar from the live FacetsAnnotation on
    // the owner thread. It is not a correctness substitute for publication's
    // exact token/value checks; it only lets GUI reconciliation distinguish a
    // notification for the unchanged pre-publication baseline from a genuine
    // Model history mutation without scanning the annotation payload.
    uint64_t                             source_annotation_timestamp = 0u;
    bool                                 structural_store_published = false;
    bool                                 has_pending_work           = true;
    // Explicit Legacy/publisher callers may request an eager private selector
    // repair. The Authority hot path leaves this false and synchronizes that
    // derived cache only when authority is handed back to a Legacy tool.
    bool                                 require_live_selector_repair = false;
    // Internal detached-worker mode. The task has already captured the exact
    // immutable Store snapshot plus frozen topology, so prepare() must not
    // enable the optional TriangleMesh-based diagnostic round trip. Production
    // integrity checks are unchanged; CREALITY_PAINT_FULL_COMPAT_VERIFY remains
    // available on synchronous diagnostic/consumer paths.
    bool                                 immutable_worker_inputs      = false;
    // Detached producers may request bounded streamed workspace when their
    // immutable snapshot semantics are supported. The worker rechecks the
    // final composed default state before selecting it. Inherited baselines
    // are normalized/composed in bounded facet batches first.
    bool                                 prefer_streamed_plan         = false;
    // Publication-only preparation may retire private proof arrays after all
    // checks and packed selector copies have been sealed. Ordinary candidates
    // keep their complete plan, and explicit full verification always does.
    bool                                 publication_only_candidate   = false;
    // Internal detached Page adapter already owns the keyed execution lane.
    bool                                 page_worker_lane_owned       = false;
    // Required only when the Store default is Inherited. This immutable
    // process-local value is the exact legacy baseline captured at reload.
    // Detached workers share it without copying; it is never serialized as a
    // second 3MF representation.
    std::shared_ptr<const TriangleSelector::TriangleSplittingData>
                                         inherited_legacy_baseline;
    // Optional lifetime-owned cancellation flag used only by detached tasks.
    // Pure materialization checks it between its large phases; synchronous
    // callers leave it null. It is never dereferenced after prepare() returns.
    const std::atomic<bool>*              cancellation_requested      = nullptr;
    // Optional speculation ceiling. Never promoted by learned consumer budgets.
    uint64_t                            preparation_byte_limit = 0u;
    // Retains the process-wide preparation slot until a cancelled worker has
    // released its Store/plan, even after its GUI handle is destroyed.
    std::shared_ptr<const void>          preparation_lifetime;
    // Optional preparation yields to canvas gestures between CPU work units.
    // Mandatory consumers leave this empty and retain ordinary scheduling.
    std::shared_ptr<SurfacePaintBackgroundWorkControl> background_work;
    SurfacePaintCompatibilityBudget      budget                     = SurfacePaintCompatibilityBudget::unlimited();
};

// Compact, registry-neutral proof that an exact legacy projection was already
// produced for one complete structural Store value. History may retain this
// receipt without retaining the materialization plan. store_identity includes
// both visible and structural hashes; a receipt may be rebound only when that
// complete identity and the mesh/domain epochs still match the target.
struct GpuPaintHierarchyCompatibilityHistoryReceipt
{
    uint32_t                             bridge_version =
        kGpuPaintHierarchyCompatibilityBridgeVersion;
    uint64_t                             volume_id =
        std::numeric_limits<uint64_t>::max();
    SurfacePaintRevision                 revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    uint64_t                             mesh_hash = 0u;
    bool                                 composed_projection = false;
    std::shared_ptr<const SurfacePaintCompatibilityTopology> topology;
    // Shares the validated canonical ordering/hash paired with topology. All
    // receipts produced by this bridge populate it, so history adoption can
    // verify/install topology in O(1) without sorting or hashing every edge.
    std::shared_ptr<const SurfacePaintCanonicalCompatibilityTopology>
                                         canonical_topology;
    uint64_t                             topology_hash = 0u;
    uint64_t                             annotation_token = 0u;
    uint64_t                             selector_bit_count = 0u;
    SurfacePaintCompatibilityBarrierToken barrier;
};

// Target tuple supplied by Undo/Redo or re-entry after its private structural
// Store candidate has been selected. revision may be a synthetic history
// revision, but mesh/domain epochs and the complete Store identity must remain
// identical to the sealed receipt being adopted.
struct GpuPaintHierarchyCompatibilityHistoryAdoptionRequest
{
    uint32_t                             bridge_version =
        kGpuPaintHierarchyCompatibilityBridgeVersion;
    GpuPaintHierarchyRolloutStage        rollout_stage =
        GpuPaintHierarchyRolloutStage::Disabled;
    uint64_t                             volume_id =
        std::numeric_limits<uint64_t>::max();
    SurfacePaintRevision                 revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    uint64_t                             mesh_hash = 0u;
    // The caller may set this only after proving that current_mesh is the
    // same immutable mesh object whose cached volume/revision-scoped hash is
    // supplied above. It avoids a full geometry hash during re-entry; false
    // retains the bridge's independent fail-closed mesh scan.
    bool                                 mesh_identity_prevalidated = false;
    // The caller may reuse a token only when it hashed this exact live
    // FacetsAnnotation value and captured its non-zero timestamp in the same
    // owner-thread reconciliation. The bridge rechecks the timestamp before
    // and immediately before publication, avoiding a second whole-selector
    // hash while still rejecting any intervening annotation mutation.
    bool                                 annotation_identity_prevalidated = false;
    uint64_t                             annotation_timestamp = 0u;
    uint64_t                             annotation_token = 0u;
    bool                                 structural_store_published = false;
    bool                                 has_pending_work = true;
};

struct GpuPaintHierarchyCompatibilityReport
{
    GpuPaintHierarchyCompatibilityStatus status                 = GpuPaintHierarchyCompatibilityStatus::InvalidInput;
    SurfacePaintCompatibilityResult      materialization_result = SurfacePaintCompatibilityResult::InvalidInput;
    SurfacePaintCompatibilityBuildReport materialization_report;
    // Page producer details permit a bounded-root failure to use the existing
    // asynchronous consumer fallback without retrying the same failed route.
    uint32_t                             page_materialization_failure = 0u;
    bool                                 page_final_producer = false;
    uint64_t                             expected_mesh_hash    = 0u;
    uint64_t                             actual_mesh_hash      = 0u;
    uint64_t                             expected_topology_hash = 0u;
    uint64_t                             actual_topology_hash   = 0u;
    uint64_t                             expected_plan_hash    = 0u;
    uint64_t                             actual_plan_hash      = 0u;
    uint64_t                             selector_bit_count    = 0u;
    uint64_t                             publication_count     = 0u;
    GpuPaintHierarchyCompatibilityStaleReason stale_reason =
        GpuPaintHierarchyCompatibilityStaleReason::None;
    uint64_t expected_previous_annotation_token     = 0u;
    uint64_t actual_previous_annotation_token       = 0u;
    uint64_t expected_previous_annotation_timestamp = 0u;
    uint64_t actual_previous_annotation_timestamp   = 0u;
    uint64_t live_annotation_timestamp              = 0u;
    bool                                 annotation_changed    = false;
    bool                                 annotation_unchanged  = true;
    bool                                 live_selector_synchronized = false;
    bool previous_publication_scalar_match = false;
    bool previous_publication_exact_match  = false;
    bool live_annotation_timestamp_match   = false;
    bool live_annotation_exact_match       = false;
    bool live_prepared_annotation_exact_match = false;
    bool publication_baseline_rebased      = false;
    bool                                 legacy_path_preserved = true;
};

struct GpuPaintHierarchyCompatibilityCandidateMemory
{
    uint64_t plan_capacity_bytes = 0;
    uint64_t selector_capacity_bytes = 0;
    uint64_t annotation_capacity_bytes = 0;
    uint64_t shared_previous_annotation_capacity_bytes = 0;
};

class GpuPaintHierarchyCompatibilityCandidate
{
public:
    GpuPaintHierarchyCompatibilityCandidate();
    ~GpuPaintHierarchyCompatibilityCandidate();
    GpuPaintHierarchyCompatibilityCandidate(GpuPaintHierarchyCompatibilityCandidate&&) noexcept;
    GpuPaintHierarchyCompatibilityCandidate& operator=(GpuPaintHierarchyCompatibilityCandidate&&) noexcept;
    GpuPaintHierarchyCompatibilityCandidate(const GpuPaintHierarchyCompatibilityCandidate&)            = delete;
    GpuPaintHierarchyCompatibilityCandidate& operator=(const GpuPaintHierarchyCompatibilityCandidate&) = delete;

    bool                                                ready() const;
    // A diagnostic switch enabled after trimming requires a fresh exact plan.
    bool                                                requires_full_plan_rebuild() const;
    uint64_t                                            volume_id() const;
    const SurfacePaintRevision&                         revision() const;
    const SurfacePaintSparseStructuralIdentity&         store_identity() const;
    uint64_t                                            mesh_hash() const;
    // O(1) baseline identity captured before detached preparation. A zero
    // value denotes a synchronous candidate whose existing exact history proof
    // remains authoritative.
    uint64_t                                            source_annotation_timestamp() const;
    uint64_t                                            topology_hash() const;
    uint64_t                                            plan_hash() const;
    // Stable digest prepared together with selector_data. Publication and the
    // project registry consume this scalar instead of rescanning a multi-million
    // facet payload on the GUI thread.
    uint64_t                                            annotation_token() const;
    const SurfacePaintCompatibilityTopology&            topology() const;
    // A publication-only candidate keeps plan scalars but retires its arrays.
    const SurfacePaintCompatibilityMaterializationPlan& plan() const;
    const TriangleSelector::TriangleSplittingData&      selector_data() const;
    // Payload capacities only, queried after terminal publication or by the
    // owning worker. Shared predecessor capacity is not a new allocation.
    GpuPaintHierarchyCompatibilityCandidateMemory       retained_memory() const noexcept;
    const SurfacePaintCompatibilityBarrierToken&        barrier_token() const;
    // Fast-path marker set by the commit flow after the derived-view selector
    // import succeeded. publish() uses it to decide whether a private
    // whole-mesh selector must be rebuilt to repair the live selector.
    void                                                set_derived_selector_synced(bool synced);
    // A Page candidate binds the exact immutable owners, independently of the
    // optional legacy Store projection. Hash equality alone is insufficient.
    bool page_baseline_matches(const GpuPaintCanonicalPageBaseline&) const noexcept;
    bool page_native() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;

    friend struct GpuPaintPageCompatibilityAccess;

    friend class GpuPaintHierarchyCompatibilityOwner;
    friend bool gpu_paint_start_hierarchy_compatibility_materialization(
        GpuPaintHierarchyCompatibilityMaterializationTask&,
        const class GpuPaintHierarchyCompatibilityOwner&,
        const SurfacePaintSparseStructuralStore&,
        std::optional<SurfacePaintHierarchySnapshot>,
        const GpuPaintHierarchyCompatibilityPrepareRequest&);
    friend GpuPaintHierarchyCompatibilityStatus gpu_paint_prepare_hierarchy_compatibility_candidate(
        class GpuPaintHierarchyCompatibilityOwner&,
        const SurfacePaintSparseStructuralStore&,
        const TriangleMesh&,
        const GpuPaintHierarchyCompatibilityPrepareRequest&,
        GpuPaintHierarchyCompatibilityCandidate&,
        GpuPaintHierarchyCompatibilityReport&,
        const SurfacePaintHierarchySnapshot*);
    friend GpuPaintHierarchyCompatibilityStatus gpu_paint_publish_hierarchy_compatibility_candidate(
        class GpuPaintHierarchyCompatibilityOwner&,
        GpuPaintHierarchyCompatibilityCandidate&,
        const SurfacePaintSparseStructuralStore&,
        const TriangleMesh&,
        Slic3r::FacetsAnnotation&,
        TriangleSelector*,
        GpuPaintHierarchyCompatibilityReport&);
    friend GpuPaintHierarchyCompatibilityStatus gpu_paint_cancel_hierarchy_compatibility_candidate(
        class GpuPaintHierarchyCompatibilityOwner&, GpuPaintHierarchyCompatibilityCandidate&);
    friend bool
    gpu_paint_capture_hierarchy_compatibility_history_receipt(
        const GpuPaintHierarchyCompatibilityCandidate&,
        GpuPaintHierarchyCompatibilityHistoryReceipt&) noexcept;
    friend GpuPaintHierarchyCompatibilityStatus
    gpu_paint_adopt_hierarchy_compatibility_history_candidate(
        class GpuPaintHierarchyCompatibilityOwner&,
        GpuPaintHierarchyCompatibilityCandidate&,
        const SurfacePaintSparseStructuralStore&, const TriangleMesh&,
        const Slic3r::FacetsAnnotation&,
        const GpuPaintHierarchyCompatibilityHistoryAdoptionRequest&,
        GpuPaintHierarchyCompatibilityReport&) noexcept;
};

// One owner belongs to one mesh authority lifetime and must be called only on
// the thread that constructed it. It retains immutable logical compatibility
// data only after annotation publication. Copying an owner intentionally keeps
// the original owner-thread binding; a copied owner is not a thread handoff.
class GpuPaintHierarchyCompatibilityOwner
{
public:
    GpuPaintHierarchyCompatibilityOwner();

    bool on_owner_thread() const;
    // True once an Authority-stage caller identifies a published structural
    // Store that requires compatibility publication. It remains true across a
    // failed materialization so save/slice admission cannot silently treat a
    // failed Authority publication as an unrelated legacy model.
    bool                                         requires_compatibility_publication() const;
    bool                                         has_published_compatibility() const;
    uint64_t                                     publication_count() const;
    uint64_t                                     published_annotation_token() const;
    uint64_t                                     published_annotation_timestamp() const noexcept;
    const SurfacePaintCompatibilityBarrierToken* published_barrier_token() const;
    bool                                         published_annotation_matches(const Slic3r::FacetsAnnotation& annotation) const;
    // O(1) owner-thread proof for model reload/history reconciliation. A
    // FacetsAnnotation timestamp is copied with undo snapshots and changes on
    // mutation, so matching it with the retained publication tuple avoids
    // rebuilding or rescanning a multi-million-facet selector.
    bool published_value_matches(
        uint64_t volume_id, const SurfacePaintRevision& revision,
        const SurfacePaintSparseStructuralIdentity& store_identity,
        uint64_t mesh_hash, const Slic3r::FacetsAnnotation& annotation) const noexcept;

private:
    friend GpuPaintHierarchyCompatibilityStatus gpu_paint_prepare_published_page_history_baseline(
        const GpuPaintAuthorityProjectRegistry&, const GpuPaintAuthorityModelVolumeKey&,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>&, const GpuPaintCanonicalPageBaseline&,
        const Slic3r::ModelVolume&, const std::shared_ptr<const TriangleMesh>&, uint64_t,
        const GpuPaintHierarchyCompatibilityOwner&, GpuPaintHierarchyCompatibilityOwner&,
        GpuPaintHierarchyCompatibilityReport&) noexcept;
    struct PublishedRecord;

    std::thread::id                        m_owner_thread;
    bool                                   m_publication_required = false;
    bool                                   m_has_published        = false;
    uint64_t                               m_publication_count    = 0u;
    std::shared_ptr<const PublishedRecord> m_published;
    // Frozen per-mesh topology is expensive to build on a 1M+ facet mesh and is
    // invariant for the mesh lifetime, so cache it by mesh hash across strokes.
    std::shared_ptr<const SurfacePaintCompatibilityTopology> m_cached_topology;
    // Canonicalized (sorted + hashed) form of the same frozen topology. The
    // hot commit path uses it to skip the O(facet_count * log facet_count)
    // sort/validation/hash passes on every stroke commit.
    std::shared_ptr<const SurfacePaintCanonicalCompatibilityTopology>
        m_cached_canonical_topology;
    // Both cached topology representations are keyed by this frozen mesh hash.
    uint64_t m_cached_topology_mesh_hash = 0u;

    friend struct GpuPaintPageCompatibilityAccess;

    friend GpuPaintHierarchyCompatibilityStatus gpu_paint_require_hierarchy_compatibility_publication(GpuPaintHierarchyCompatibilityOwner&,
                                                                                                      GpuPaintHierarchyRolloutStage);
    friend bool gpu_paint_hierarchy_compatibility_has_prewarmed_topology(
        const GpuPaintHierarchyCompatibilityOwner&, uint64_t);
    friend GpuPaintHierarchyCompatibilityStatus
    gpu_paint_install_hierarchy_compatibility_prewarm(
        GpuPaintHierarchyCompatibilityOwner&,
        const GpuPaintHierarchyCompatibilityPrewarmSnapshot&);
    friend bool gpu_paint_start_hierarchy_compatibility_materialization(
        GpuPaintHierarchyCompatibilityMaterializationTask&,
        const GpuPaintHierarchyCompatibilityOwner&,
        const SurfacePaintSparseStructuralStore&,
        std::optional<SurfacePaintHierarchySnapshot>,
        const GpuPaintHierarchyCompatibilityPrepareRequest&);
    friend GpuPaintHierarchyCompatibilityStatus gpu_paint_prepare_hierarchy_compatibility_candidate(
        GpuPaintHierarchyCompatibilityOwner&,
        const SurfacePaintSparseStructuralStore&,
        const TriangleMesh&,
        const GpuPaintHierarchyCompatibilityPrepareRequest&,
        GpuPaintHierarchyCompatibilityCandidate&,
        GpuPaintHierarchyCompatibilityReport&,
        const SurfacePaintHierarchySnapshot*);
    friend GpuPaintHierarchyCompatibilityStatus gpu_paint_publish_hierarchy_compatibility_candidate(GpuPaintHierarchyCompatibilityOwner&,
                                                                                                    GpuPaintHierarchyCompatibilityCandidate&,
                                                                                                     const SurfacePaintSparseStructuralStore&,
                                                                                                     const TriangleMesh&,
                                                                                                     Slic3r::FacetsAnnotation&,
                                                                                                     TriangleSelector*,
                                                                                                     GpuPaintHierarchyCompatibilityReport&);
    friend GpuPaintHierarchyCompatibilityStatus gpu_paint_cancel_hierarchy_compatibility_candidate(GpuPaintHierarchyCompatibilityOwner&,
                                                                                                   GpuPaintHierarchyCompatibilityCandidate&);
    friend GpuPaintHierarchyCompatibilityStatus gpu_paint_acquire_hierarchy_compatibility_barrier(const GpuPaintHierarchyCompatibilityOwner&,
                                                                                                  GpuPaintHierarchyRolloutStage,
                                                                                                  GpuPaintHierarchyCompatibilityConsumer,
                                                                                                  const SurfacePaintSparseStructuralStore&,
                                                                                                  const TriangleMesh&,
                                                                                                  const Slic3r::FacetsAnnotation&,
                                                                                                  bool,
                                                                                                   SurfacePaintCompatibilityBarrierToken&,
                                                                                                   GpuPaintHierarchyCompatibilityReport&);
    friend bool
    gpu_paint_capture_hierarchy_compatibility_history_receipt(
        const GpuPaintHierarchyCompatibilityOwner&,
        GpuPaintHierarchyCompatibilityHistoryReceipt&) noexcept;
    friend GpuPaintHierarchyCompatibilityStatus
    gpu_paint_adopt_hierarchy_compatibility_history_receipt(
        GpuPaintHierarchyCompatibilityOwner&,
        const SurfacePaintSparseStructuralStore&, const TriangleMesh&,
        const Slic3r::FacetsAnnotation&,
        const GpuPaintHierarchyCompatibilityHistoryAdoptionRequest&,
        const GpuPaintHierarchyCompatibilityHistoryReceipt&,
        GpuPaintHierarchyCompatibilityReport&) noexcept;
    friend GpuPaintHierarchyCompatibilityStatus
    gpu_paint_adopt_hierarchy_compatibility_history_candidate(
        GpuPaintHierarchyCompatibilityOwner&,
        GpuPaintHierarchyCompatibilityCandidate&,
        const SurfacePaintSparseStructuralStore&, const TriangleMesh&,
        const Slic3r::FacetsAnnotation&,
        const GpuPaintHierarchyCompatibilityHistoryAdoptionRequest&,
        GpuPaintHierarchyCompatibilityReport&) noexcept;
};

bool gpu_paint_hierarchy_compatibility_has_prewarmed_topology(
    const GpuPaintHierarchyCompatibilityOwner& owner, uint64_t mesh_hash);

// GUI/owner-thread install of a completed immutable worker result. This is a
// shared_ptr swap only; all O(facet_count) work happened in the background.
GpuPaintHierarchyCompatibilityStatus
gpu_paint_install_hierarchy_compatibility_prewarm(
    GpuPaintHierarchyCompatibilityOwner& owner,
    const GpuPaintHierarchyCompatibilityPrewarmSnapshot& snapshot);

// Starts exact plan/selector materialization for one already-published Store
// revision. All large inputs are either shared immutable values or moved into
// the worker. The call performs no hierarchy/selector scan on the GUI thread.
bool gpu_paint_start_hierarchy_compatibility_materialization(
    GpuPaintHierarchyCompatibilityMaterializationTask& task,
    const GpuPaintHierarchyCompatibilityOwner& owner,
    const SurfacePaintSparseStructuralStore& published_store,
    std::optional<SurfacePaintHierarchySnapshot> canonical_snapshot,
    const GpuPaintHierarchyCompatibilityPrepareRequest& request);

// Page-native producers retain only final encoded values and bounded root
// scratch. They never request or construct the complete CPU Store.
bool gpu_paint_start_page_final_compatibility_materialization(
    GpuPaintHierarchyCompatibilityMaterializationTask& task,
    const GpuPaintHierarchyCompatibilityOwner& owner,
    const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintHierarchyCompatibilityPrepareRequest& request);

GpuPaintHierarchyCompatibilityStatus gpu_paint_prepare_page_final_compatibility(
    GpuPaintHierarchyCompatibilityOwner& owner,
    const GpuPaintCanonicalPageBaseline& baseline,
    const TriangleMesh& mesh,
    const GpuPaintHierarchyCompatibilityPrepareRequest& request,
    GpuPaintHierarchyCompatibilityCandidate& out_candidate,
    GpuPaintHierarchyCompatibilityReport& out_report);

GpuPaintHierarchyCompatibilityStatus gpu_paint_publish_page_final_compatibility(
    GpuPaintHierarchyCompatibilityOwner& owner,
    GpuPaintHierarchyCompatibilityCandidate& candidate,
    const GpuPaintCanonicalPageBaseline& current_page,
    const TriangleMesh& current_mesh,
    Slic3r::FacetsAnnotation& annotation,
    GpuPaintHierarchyCompatibilityReport& out_report);

// Non-blocking identity/status poll. A nullopt snapshot passed to start() asks
// the detached worker to export the shared immutable Store hierarchy itself;
// this poll lets save/slice and Legacy hand-off reuse that producer without a
// GUI-thread hierarchy copy or synchronous materialization.
GpuPaintHierarchyCompatibilityPrewarmStatus
gpu_paint_poll_hierarchy_compatibility_materialization(
    const GpuPaintHierarchyCompatibilityMaterializationTask& task,
    GpuPaintHierarchyCompatibilityMaterializationSnapshot& out_snapshot);

// Non-blocking GUI-thread poll/take. Ready transfers the sole private candidate
// without copying its plan or selector payload. Failed returns diagnostics;
// Running and Idle leave all outputs empty. Callers reset the task after either
// terminal status.
GpuPaintHierarchyCompatibilityPrewarmStatus
gpu_paint_take_hierarchy_compatibility_materialization(
    GpuPaintHierarchyCompatibilityMaterializationTask& task,
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate>& out_candidate,
    GpuPaintHierarchyCompatibilityReport& out_report,
    uint64_t& out_total_us);

// Records that a structural Store has crossed the Authority boundary before
// materialization begins. This is intentionally separate from prepare(): an
// invariant fault may make the Store unavailable for preparation, but save and
// slice must still know that falling through to stale legacy annotation is
// forbidden. Lower stages and cross-thread calls leave the owner unchanged.
GpuPaintHierarchyCompatibilityStatus gpu_paint_require_hierarchy_compatibility_publication(GpuPaintHierarchyCompatibilityOwner& owner,
                                                                                           GpuPaintHierarchyRolloutStage rollout_stage);

// Builds into an isolated candidate and replaces out_candidate only on
// Prepared. Only HierarchyAuthority is admitted; lower rollout stages remain
// diagnostic and continue to use the unchanged legacy annotation path.
// trusted_canonical_snapshot is an optional zero-copy view of the exact
// published_store hierarchy. Its caller must have already proved the Store
// revision/identity and keep the snapshot alive for the duration of this call.
GpuPaintHierarchyCompatibilityStatus gpu_paint_prepare_hierarchy_compatibility_candidate(
    GpuPaintHierarchyCompatibilityOwner&                owner,
    const SurfacePaintSparseStructuralStore&            published_store,
    const TriangleMesh&                                 mesh,
    const GpuPaintHierarchyCompatibilityPrepareRequest& request,
    GpuPaintHierarchyCompatibilityCandidate&            out_candidate,
    GpuPaintHierarchyCompatibilityReport&               out_report,
    const SurfacePaintHierarchySnapshot* trusted_canonical_snapshot =
        nullptr);

// Revalidates the live Store/mesh identities and the candidate's sealed prepared
// receipt, then publishes its move-ready selector values to annotation and the
// retained owner record. The exact plan remains private and is released after
// its topology/hash/barrier scalars have been sealed; it is never permanent
// published state. Production publication performs no plan/selector scan;
// CREALITY_PAINT_FULL_COMPAT_VERIFY restores the diagnostic whole-value audit.
// The live selector must reference current_mesh. Every allocation completes
// before the no-throw publication boundary, so on failure annotation,
// live_selector, and the previous record remain unchanged and the candidate
// remains ready for explicit cancellation or diagnosis.
GpuPaintHierarchyCompatibilityStatus gpu_paint_publish_hierarchy_compatibility_candidate(
    GpuPaintHierarchyCompatibilityOwner&     owner,
    GpuPaintHierarchyCompatibilityCandidate& candidate,
    const SurfacePaintSparseStructuralStore& current_store,
    const TriangleMesh&                      current_mesh,
    Slic3r::FacetsAnnotation&                        annotation,
    TriangleSelector*                        live_selector,
    GpuPaintHierarchyCompatibilityReport&    out_report);

GpuPaintHierarchyCompatibilityStatus gpu_paint_cancel_hierarchy_compatibility_candidate(GpuPaintHierarchyCompatibilityOwner&     owner,
                                                                                         GpuPaintHierarchyCompatibilityCandidate& candidate);

// Captures the compact immutable proof needed by project/history storage. The
// receipt owns only shared frozen topology plus scalar identities; it never
// retains a materialization plan or copies selector data.
bool gpu_paint_capture_hierarchy_compatibility_history_receipt(
    const GpuPaintHierarchyCompatibilityOwner& source_owner,
    GpuPaintHierarchyCompatibilityHistoryReceipt& out_receipt) noexcept;

// Captures the same compact proof before normal owner publication, allowing a
// project registry transaction to stage history atomically with the ready
// candidate. This is an O(1), non-consuming operation: it shares immutable
// topology and validates only the candidate's already-sealed scalar receipt.
bool gpu_paint_capture_hierarchy_compatibility_history_receipt(
    const GpuPaintHierarchyCompatibilityCandidate& source_candidate,
    GpuPaintHierarchyCompatibilityHistoryReceipt& out_receipt) noexcept;

// Prepare a private local annotation predecessor from an actual Published Page
// checkpoint. The Registry re-leases the exact immutable target; the actual
// Model member, geometry owner and annotation epoch must still match. The
// expected immutable geometry owner and key.mesh_hash must come from the same
// already-validated frozen geometry cache (as with mesh_identity_prevalidated).
// This check does not rescan source geometry. The checkpoint may be the Model
// predecessor of a different, still-unpublished Page history target. This
// never materializes a CPU Store, changes Model, commits Page history, or
// publishes the Registry. A typed ExactImportOrigin checkpoint may instead
// restore the already-Published selector value without allocating topology;
// it remains StoreProjection and cannot export a full-topology history receipt.
// Failure leaves out_private_owner unchanged.
GpuPaintHierarchyCompatibilityStatus gpu_paint_prepare_published_page_history_baseline(
    const GpuPaintAuthorityProjectRegistry& registry,
    const GpuPaintAuthorityModelVolumeKey& key,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_page_owner,
    const GpuPaintCanonicalPageBaseline& target_baseline,
    const Slic3r::ModelVolume& actual_volume,
    const std::shared_ptr<const TriangleMesh>& expected_mesh_owner,
    uint64_t expected_annotation_epoch,
    const GpuPaintHierarchyCompatibilityOwner& previous_owner,
    GpuPaintHierarchyCompatibilityOwner& out_private_owner,
    GpuPaintHierarchyCompatibilityReport& out_report) noexcept;

struct GpuPaintPageHistoryAnnotationPreparationReport {
    GpuPaintHierarchyCompatibilityAdmission admission = GpuPaintHierarchyCompatibilityAdmission::NotApplicable;
    const char* reason = "not_attempted";
    SurfacePaintRevision source_revision {};
    SurfacePaintRevision target_revision {};
    bool baseline_rebound = false;
    bool registry_rebound = false;
    bool current_published_predecessor = false;
    bool annotation_receipt_only = false;
};

// Shared application-history preparation. Select Model's proven Published
// predecessor independently of the Page history target, then privately prepare
// its local annotation baseline. Only an exactly matching Published target may
// stage a Registry rebind. The caller still owns the directed history preflight
// and commits Page history before installing these no-throw private results.
// No Model, live Registry, Page owner or previous compatibility owner is changed.
// Validation only checks the predecessor without copying the selector stream.
// Failure leaves both private output owners unchanged; reports describe failure.
GpuPaintHierarchyCompatibilityAdmission gpu_paint_prepare_page_history_annotation_baseline(
    const GpuPaintAuthorityProjectRegistry& registry,
    const GpuPaintAuthorityModelVolumeKey& key,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_page_owner,
    const GpuPaintCanonicalPageBaseline& target_baseline,
    const Slic3r::ModelVolume& actual_volume,
    const std::shared_ptr<const TriangleMesh>& expected_mesh_owner,
    uint64_t expected_annotation_epoch,
    const GpuPaintHierarchyCompatibilityOwner& previous_owner,
    GpuPaintHierarchyCompatibilityOwner& out_private_owner,
    std::unique_ptr<GpuPaintAuthorityProjectRegistry>& out_private_registry,
    GpuPaintPageHistoryAnnotationPreparationReport& out_report,
    GpuPaintAuthorityProjectReport& out_project_report,
    GpuPaintHierarchyCompatibilityReport& out_compatibility_report,
    bool validate_only = false) noexcept;

// Rebinds a previously sealed exact projection to a synthetic history revision
// of the same complete Store value. The live annotation is token-verified and
// copied privately into a compact PublishedRecord; annotation itself is never
// mutated. All validation/allocation precedes the no-throw owner publication.
GpuPaintHierarchyCompatibilityStatus
gpu_paint_adopt_hierarchy_compatibility_history_receipt(
    GpuPaintHierarchyCompatibilityOwner& target_owner,
    const SurfacePaintSparseStructuralStore& target_store,
    const TriangleMesh& current_mesh,
    const Slic3r::FacetsAnnotation& live_annotation,
    const GpuPaintHierarchyCompatibilityHistoryAdoptionRequest& request,
    const GpuPaintHierarchyCompatibilityHistoryReceipt& receipt,
    GpuPaintHierarchyCompatibilityReport& out_report) noexcept;

// Ready-candidate fallback for a detached result whose Store value is exact but
// whose revision must be rebound by history. Exact selector equality is checked
// in addition to the sealed token. Success consumes the candidate and releases
// its full plan/quota lease only after compact owner publication. Failure keeps
// the candidate and prior compact publication unchanged, while an admitted
// Authority request still records the owner's fail-closed publication duty.
GpuPaintHierarchyCompatibilityStatus
gpu_paint_adopt_hierarchy_compatibility_history_candidate(
    GpuPaintHierarchyCompatibilityOwner& target_owner,
    GpuPaintHierarchyCompatibilityCandidate& source_candidate,
    const SurfacePaintSparseStructuralStore& target_store,
    const TriangleMesh& current_mesh,
    const Slic3r::FacetsAnnotation& live_annotation,
    const GpuPaintHierarchyCompatibilityHistoryAdoptionRequest& request,
    GpuPaintHierarchyCompatibilityReport& out_report) noexcept;

// Save and slice call the same admission function on the owner thread. The
// consumer label is intentionally excluded from token hashing, so both obtain
// byte-identical tokens for one published snapshot. Pending work, missing
// annotation publication, or any Store/mesh/annotation drift is rejected; the
// caller must never infer that old annotation data is current.
GpuPaintHierarchyCompatibilityStatus gpu_paint_acquire_hierarchy_compatibility_barrier(const GpuPaintHierarchyCompatibilityOwner& owner,
                                                                                       GpuPaintHierarchyRolloutStage          rollout_stage,
                                                                                       GpuPaintHierarchyCompatibilityConsumer consumer,
                                                                                       const SurfacePaintSparseStructuralStore& current_store,
                                                                                       const TriangleMesh&     current_mesh,
                                                                                       const Slic3r::FacetsAnnotation& annotation,
                                                                                       bool                    has_pending_work,
                                                                                       SurfacePaintCompatibilityBarrierToken& out_token,
                                                                                       GpuPaintHierarchyCompatibilityReport&  out_report);

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GUI_GpuPaintHierarchyCompatibilityBridge_hpp_
