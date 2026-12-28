#ifndef slic3r_GUI_GpuPaintCompatibilityProjectCoordinator_hpp_
#define slic3r_GUI_GpuPaintCompatibilityProjectCoordinator_hpp_

// Project-lifetime continuation for exact legacy compatibility publication.
//
// Interactive paint owns a detached materialization task only while its
// Phase-1 resources are active. Closing the gizmo must not cancel or strand a
// successfully committed Store revision merely because the derived legacy
// projection finishes a few milliseconds later. This coordinator accepts that
// move-only task at close, retains only CPU/shared immutable values, and posts
// the terminal result back to the GUI thread. It owns no GL objects and never
// changes GPU authority.

#include "../Authority/AuthorityProjectRegistry.hpp"
#include "HierarchyCompatibilityBridge.hpp"
#include "PageCompatibilityHandoffPolicy.hpp"
#include "../Authority/SparseHierarchyStoreBridge.hpp"
#include "../Authority/CanonicalStoreValue.hpp"

#include <cstdint>
#include <memory>
#include <functional>

namespace Slic3r::GUI {

class GLGizmoPainterBase;

// An exact completed speculative result can cross the Scene-first teardown.
// It owns no GL state and its Model publication still waits for Scene proof.
struct GpuPaintPreparedPageCompatibility {
    // Destroy after both large payload owners, including failed handoffs.
    std::shared_ptr<const void> preparation_lifetime;
    // A cancelled producer must retire before a new full projection starts.
    std::weak_ptr<const void> retiring_preparation;
    std::weak_ptr<const void> retiring_cold_history;
    GpuPaintCanonicalPageBaseline baseline;
    std::unique_ptr<GpuPaintSparseHierarchyStoreOwner> store;
    GpuPaintPageStoreProjectionWitness projection_witness;
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> candidate;
};

// Registers the immutable Page obligation before the painter releases its GL
// owners. CPU preparation may continue while painting; Model publication and the
// leaving-gizmo snapshot remain ordered behind the exact receipt. An explicit
// current-scope handoff may retry a Failed exact immutable value; timer polls
// never retry it or ignore a changed Model/mesh/Page/annotation epoch.
bool gpu_paint_handoff_page_compatibility_to_project(
    const GpuPaintAuthorityModelVolumeKey& key,
    const GpuPaintCanonicalPageBaseline& baseline,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    GpuPaintHierarchyCompatibilityPrewarmTask& topology_prewarm,
    const std::shared_ptr<const SurfacePaintFacetTopology>& topology,
    const std::shared_ptr<const TriangleMesh>& mesh,
    const GpuPaintHierarchyCompatibilityOwner& compatibility,
    uint64_t source_annotation_timestamp, size_t snapshot_time,
    bool* newly_accepted = nullptr,
    GpuPaintPreparedPageCompatibility* prepared = nullptr);

// Rolls back a Page obligation accepted during an all-volume preflight when a
// later volume cannot stage its Scene resources. Detached workers observe the
// cancellation flag; the canonical Page owner remains authoritative.
void gpu_paint_cancel_page_compatibility_handoff(
    const GpuPaintAuthorityModelVolumeKey& key) noexcept;

// An active painter's mandatory local close may take over an exact Failed
// Page obligation when native Scene staging is unavailable. Validates the live
// selected painter, Model/snapshot/mesh/annotation and immutable Page first;
// Pending/Ready/Superseded never transfer. No entry is a validated no-op. Only
// this volume's terminal entry/memo is removed; project callbacks are preserved.
bool gpu_paint_take_over_failed_page_compatibility_for_local_close(
    const GLGizmoPainterBase& requesting_painter,
    const GpuPaintAuthorityModelVolumeKey& key,
    const GpuPaintCanonicalPageBaseline& baseline,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    const std::shared_ptr<const TriangleMesh>& mesh,
    uint64_t source_annotation_timestamp, size_t snapshot_time) noexcept;

// Terminal obligations still block legacy consumers and retain Page authority.
GpuPaintProjectPageState gpu_paint_project_page_state(uint64_t project_identity) noexcept;
bool gpu_paint_project_page_compatibility_pending(uint64_t project_identity) noexcept;
// Consumes the action while a Page obligation exists. Success callbacks run
// only after all project Page values have published; failures retain authority
// and do not execute a command against preceding annotation data.
bool gpu_paint_defer_project_page_action(uint64_t project_identity,
    std::function<void()> action,
    std::function<void()> on_cancel = {});

// Cancels deferred close/tool-switch actions when the local painter close
// reaches a terminal failure before project publication can resume them.
void gpu_paint_cancel_project_page_actions(uint64_t project_identity) noexcept;

// Transfers an exact running task or already-prepared candidate out of a
// painter resource. Every allocation and identity check completes before the
// move-only inputs leave the caller. On false, both caller-owned values remain
// intact and the existing fail-closed behavior is preserved.
bool gpu_paint_handoff_compatibility_to_project(
    const GpuPaintAuthorityModelVolumeKey& key,
    const GpuPaintSparseHierarchyStoreOwner& canonical_store,
    const GpuPaintHierarchyCompatibilityOwner& compatibility_owner,
    GpuPaintHierarchyCompatibilityMaterializationTask& materialization,
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate>& pending_candidate);

// Legacy O(1) owner-thread query used on rapid gizmo re-entry. It prevents a
// local resource from launching a duplicate full-model materialization while
// the project coordinator owns the exact Store tuple, including an exact
// deterministic-failure memo under the current production hard budget and
// legacy annotation epoch. New admission code should prefer the tri-state
// query below.
bool gpu_paint_project_compatibility_owns(
    const GpuPaintAuthorityModelVolumeKey& key,
    const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity,
    uint64_t source_annotation_timestamp);

// Scalar-only project-lifetime producer observation. InFlight covers both a
// running materializer and a prepared candidate waiting for safe owner-thread
// publication. DeterministicFailure is a negative cache for the exact
// project/volume/mesh/Store revision, source annotation epoch, and hard
// materialization budget. It lets re-entry, save and slice fail closed without
// rebuilding the same immutable revision. A newer revision, replacement mesh,
// source epoch, explicit invalidation, or a budget that strictly expands the
// failed hard ceiling in every constrained dimension returns NotOwned and may
// start a new producer; a same-revision identity conflict remains fail-closed.
enum class GpuPaintProjectCompatibilityState : uint8_t {
    NotOwned = 0,
    InFlight,
    DeterministicFailure
};

GpuPaintProjectCompatibilityState gpu_paint_query_project_compatibility(
    const GpuPaintAuthorityModelVolumeKey& key,
    const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity,
    uint64_t source_annotation_timestamp,
    const SurfacePaintCompatibilityBudget& budget,
    GpuPaintHierarchyCompatibilityStatus* terminal_failure_status = nullptr,
    const GpuPaintPageCompatibilityApplicationScope* current_page_scope = nullptr,
    const GpuPaintSparseHierarchyStoreOwner* current_page_projection = nullptr,
    const GpuPaintPageStoreProjectionWitness* current_projection_witness = nullptr);

// Retires only a terminal project Page obligation after the exact current
// Model/Page value is already Published in the Registry. A nonzero token may
// be reused only from the caller's exact Model proof in this same owner-thread
// transaction, fenced by scope.annotation_timestamp; zero hashes it here.
// Failed preparation alone never releases the project consumer barrier.
bool gpu_paint_retire_fulfilled_page_compatibility(
    const GpuPaintPageCompatibilityApplicationScope& current_page_scope,
    uint64_t verified_annotation_token = 0u) noexcept;

// Re-arms GUI publication after an active paint session becomes idle. A ready
// project candidate is deliberately retained while the paint gizmo is On so
// its legacy annotation update cannot invalidate the baseline timestamp of a
// newer in-progress stroke.
void gpu_paint_resume_project_compatibility_publication() noexcept;

// Cancels and forgets tasks belonging to a project that is being replaced.
// Detached workers retain their immutable inputs only until they observe the
// cancellation flag; no Model, Store authority, or GL state is mutated.
void gpu_paint_clear_project_compatibility(uint64_t project_identity) noexcept;

// Explicit per-volume invalidation for authority demotion, mesh replacement
// and other lifecycle boundaries. It cancels a running project task and also
// clears any deterministic-failure memo, allowing the next valid generation
// to make a fresh admission decision.
void gpu_paint_invalidate_project_compatibility(
    const GpuPaintAuthorityModelVolumeKey& key) noexcept;

// Keeps only one active project. This is called after Plater establishes a new
// project identity and is a no-op for entries already belonging to it.
void gpu_paint_retain_project_compatibility_only(
    uint64_t project_identity) noexcept;

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintCompatibilityProjectCoordinator_hpp_
