#ifndef slic3r_GUI_GpuPaintAuthorityProjectRegistry_hpp_
#define slic3r_GUI_GpuPaintAuthorityProjectRegistry_hpp_

// GUI-lifetime owner for the CPU authority-obligation registry.
//
// This bridge intentionally contains no Model pointer and no gizmo/Phase1/GL
// state. A Plater-like project owner resets it when replacing a project and
// enumerates every ModelObject/ModelVolume into observations before save or
// slice. The process singleton consequently survives selection and gizmo
// destruction, while explicit project_identity and ObjectID values prevent a
// delayed publication from an old project or replacement volume from being
// admitted into the new one.

#include "libslic3r/SurfacePaint/SurfacePaintAuthorityObligationRegistry.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintAnnotationTarget.hpp"
#include "SparseHierarchyStoreBridge.hpp"
#include "CanonicalStoreValue.hpp"

#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

namespace Slic3r {
class TriangleMesh;
namespace UndoRedo { struct Snapshot; }
namespace GUI {

using GpuPaintAnnotationTarget = SurfacePaintAnnotationTarget;

class GpuPaintHierarchyCompatibilityCandidate;
struct GpuPaintApplicationHistoryNavigation;

inline constexpr uint32_t kGpuPaintAuthorityProjectRegistryVersion = 1u;
inline constexpr uint32_t kGpuPaintAuthorityAnnotationTokenVersion =
    1u;
inline constexpr uint32_t kGpuPaintAuthorityCompatibilityReceiptVersion =
    1u;
inline constexpr uint64_t kGpuPaintAuthorityInvalidProjectIdentity = 0u;
inline constexpr uint64_t kGpuPaintAuthorityInvalidObjectId = 0u;

enum class GpuPaintAuthorityProjectStatus : uint8_t {
    Applied = 0,
    NoChange,
    Ready,
    NotApplicable,
    InvalidInput,
    WrongThread,
    ProjectMismatch,
    ObjectMismatch,
    CoreRejected
};

struct GpuPaintAuthorityModelVolumeKey {
    uint32_t bridge_version = kGpuPaintAuthorityProjectRegistryVersion;
    uint64_t project_identity = kGpuPaintAuthorityInvalidProjectIdentity;
    uint64_t object_id = kGpuPaintAuthorityInvalidObjectId;
    uint64_t volume_id = kSurfacePaintAuthorityInvalidVolumeId;
    uint64_t mesh_hash = 0u;
    GpuPaintAnnotationTarget annotation_target = GpuPaintAnnotationTarget::MmuSegmentation;
};

// One explicit, user-approved lossy conversion, separate from native Page
// edits. Snapshot endpoints and original bytes are retained by the project;
// suspending this boundary never discards the converted owner's redo branch.
struct GpuPaintLegacyConversionBoundary {
    GpuPaintAuthorityModelVolumeKey key;
    std::shared_ptr<const TriangleMesh> mesh;
    size_t original_snapshot = 0u, converted_snapshot = 0u;
    uint64_t original_token = 0u, converted_token = 0u;
    bool original_active = false;
};

// A short-lived, Registry-issued lease for one real application snapshot
// navigation across a history-free imported CPU epoch. No caller-written bool
// can authorize a replacement; every poll revalidates its original Published
// record and the official unchanged StoreProjection owner epoch.
class GpuPaintAuthorityImportedSnapshotNavigation {
public:
    size_t source_snapshot_time() const noexcept { return m_source; }
    size_t target_snapshot_time() const noexcept { return m_target; }
    uint64_t target_annotation_token() const noexcept { return m_target_token; }
    uint64_t target_annotation_epoch() const noexcept { return m_target_epoch; }
private:
    friend class GpuPaintAuthorityProjectRegistry;
    GpuPaintAuthorityModelVolumeKey m_key;
    uint32_t m_facets = 0u;
    size_t m_source = 0u, m_target = 0u;
    uint64_t m_target_token = 0u, m_target_epoch = 0u;
    SurfacePaintAuthorityObligationRecord m_record;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> m_seed;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> m_value;
    GpuPaintCanonicalPageHistorySnapshot m_seed_snapshot;
};

struct GpuPaintAuthorityProjectClaim {
    GpuPaintAuthorityModelVolumeKey key;
    SurfacePaintAuthorityClaim authority;
};

// Bounded, immutable proof retained beside one structural history state. It
// deliberately excludes the model-sized materialization plan and selector
// payload. The topology owner is shared across receipts for one mesh; all other
// fields are scalars produced by the exact compatibility publication.
//
// source_revision is the revision at which this proof was originally built.
// Undo/Redo advances commit_revision monotonically, so consumers must rebase
// barrier with surface_paint_rebase_compatibility_barrier_token() before using
// the receipt for the replayed Store revision.
// ExactImportOrigin proves one retained Published StoreProjection annotation.
// It contains no adjacency topology and must never authorize a topology consumer.
enum class GpuPaintAuthorityCompatibilityProofKind : uint8_t {
    FullTopology = 0,
    ExactImportOrigin
};

struct GpuPaintAuthorityCompatibilityReceipt {
    GpuPaintAuthorityCompatibilityProofKind proof_kind =
        GpuPaintAuthorityCompatibilityProofKind::FullTopology;
    uint32_t receipt_version =
        kGpuPaintAuthorityCompatibilityReceiptVersion;
    SurfacePaintRevision source_revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    uint64_t annotation_token = 0u;
    SurfacePaintCompatibilityBarrierToken barrier;
    uint64_t source_topology_hash = 0u;
    std::shared_ptr<const SurfacePaintCompatibilityTopology> topology;
    std::shared_ptr<const SurfacePaintCanonicalCompatibilityTopology>
        canonical_topology;
    bool composed_projection = false;
};

// Scalar seal validation only. Registry capture additionally proves the real
// Published Store and official bounded Page-history source; callers cannot mint
// an origin checkpoint by supplying a version-2 token alone.
bool gpu_paint_exact_import_origin_receipt_valid(
    const GpuPaintAuthorityModelVolumeKey& key, uint32_t expected_facet_count,
    const GpuPaintAuthorityCompatibilityReceipt& receipt) noexcept;

struct GpuPaintAuthorityProjectPublication {
    GpuPaintAuthorityModelVolumeKey key;
    SurfacePaintAuthorityPublication authority;
    // Empty keeps claim-only/legacy rollout callers source compatible. An
    // Authority exact publication supplies this value so subsequent adjacent
    // Undo/Redo can select and rebase it without rebuilding a full plan.
    std::optional<GpuPaintAuthorityCompatibilityReceipt>
        compatibility_receipt;
};

enum class GpuPaintAuthorityCompatibilityHistoryPosition : uint8_t {
    Current = 0,
    Undo,
    Redo
};

struct GpuPaintAuthorityCompatibilityHistoryReuse {
    GpuPaintAuthorityCompatibilityReceipt receipt;
    // Rebased to the replayed Store revision. receipt.barrier remains the
    // immutable proof from source_revision.
    SurfacePaintCompatibilityBarrierToken rebased_barrier;
};

struct GpuPaintAuthorityProjectObservation {
    GpuPaintAuthorityModelVolumeKey key;
    SurfacePaintAuthorityObservation authority;
};

struct GpuPaintAuthorityProjectReport {
    GpuPaintAuthorityProjectStatus status =
        GpuPaintAuthorityProjectStatus::InvalidInput;
    SurfacePaintAuthorityObligationStatus core_status =
        SurfacePaintAuthorityObligationStatus::InvalidInput;
    uint64_t project_identity = kGpuPaintAuthorityInvalidProjectIdentity;
    uint64_t first_failed_object_id = kGpuPaintAuthorityInvalidObjectId;
    uint64_t first_failed_volume_id = kSurfacePaintAuthorityInvalidVolumeId;
    SurfacePaintCompatibilityBarrierToken published_barrier;
    uint64_t published_annotation_token = 0u;
};

// Stable digest of the exact FacetsAnnotation payload. Plater integration may
// call this with the active painter annotation get_data() both immediately
// after annotation publication and while enumerating the model for save/slice.
// Container capacities, ObjectID timestamps, and native bool layout are
// excluded. Invalid negative or non-monotonic mapping indices are rejected and
// leave out_token unchanged.
bool gpu_paint_authority_annotation_token(
    const TriangleSelector::TriangleSplittingData& data,
    uint64_t& out_token);

// Caller-serialized project owner. All methods are GUI-owner-thread only; a
// wrong-thread call is rejected before mutation. reset_project() is the sole
// cross-project transition and drops every obligation from the previous model.
class GpuPaintAuthorityProjectRegistry {
public:
    explicit GpuPaintAuthorityProjectRegistry(
        GpuPaintAnnotationTarget target = GpuPaintAnnotationTarget::MmuSegmentation);
    GpuPaintAnnotationTarget annotation_target() const { return m_annotation_target; }
    GpuPaintAuthorityProjectRegistry(
        const GpuPaintAuthorityProjectRegistry&) = default;
    GpuPaintAuthorityProjectRegistry(
        GpuPaintAuthorityProjectRegistry&&) noexcept = default;

    // The by-value parameter is a complete private deep copy before the
    // destination changes. Allocation failure therefore leaves the current
    // project registry untouched; the final swap performs no allocation and
    // is suitable for History's preflight-then-publish sequence. Copying keeps
    // the source owner-thread ID and swap exchanges that ID with the complete
    // state, so callers must derive/publish candidates on the live registry's
    // owner thread rather than constructing them on a worker.
    GpuPaintAuthorityProjectRegistry& operator=(
        GpuPaintAuthorityProjectRegistry other);
    void swap(GpuPaintAuthorityProjectRegistry& other) noexcept;

    bool on_owner_thread() const;
    uint64_t project_identity() const { return m_project_identity; }
    size_t authority_volume_count() const { return m_volume_owners.size(); }

    // Register only after a real GizmoAction snapshot captured the unchanged
    // original. The caller owns its accounted immutable payload; no copy of
    // the annotation or mesh is made here. Failure is atomic.
    GpuPaintAuthorityProjectStatus record_legacy_conversion(
        const GpuPaintAuthorityModelVolumeKey& key,
        std::shared_ptr<const TriangleMesh> mesh,
        std::shared_ptr<const TriangleSelector::TriangleSplittingData> original,
        uint64_t original_token, uint64_t converted_token,
        const std::vector<UndoRedo::Snapshot>& snapshots, size_t before, size_t after,
        GpuPaintAuthorityProjectReport& report);
    bool legacy_conversion_boundary(const std::vector<UndoRedo::Snapshot>& snapshots,
        size_t active, size_t target, GpuPaintLegacyConversionBoundary& boundary) const;
    // Retain native redo at the exact conversion Undo edge even while the
    // unchanged imported CPU seed is the only Published compatibility value.
    // Bind an already Published import at its exact native history origin.
    // Used only on a private registry before crossing a gizmo lifetime.
    GpuPaintAuthorityProjectStatus retain_published_origin_page(
        const GpuPaintAuthorityModelVolumeKey& key, const std::shared_ptr<const TriangleMesh>& mesh,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& page, uint64_t source_token,
        GpuPaintAuthorityProjectReport& out_report);
    GpuPaintAuthorityProjectStatus retain_legacy_conversion_page(
        const GpuPaintLegacyConversionBoundary& boundary,
        const std::vector<UndoRedo::Snapshot>& snapshots, size_t active, size_t target,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& runtime_page,
        uint64_t source_token, GpuPaintAuthorityProjectReport& report);
    GpuPaintAuthorityProjectStatus prepare_legacy_conversion_navigation(
        const GpuPaintLegacyConversionBoundary& boundary,
        const std::shared_ptr<const TriangleMesh>& mesh, uint64_t source_token,
        std::unique_ptr<GpuPaintAuthorityProjectRegistry>& candidate,
        GpuPaintAuthorityProjectReport& report) const;
    // A cheap hint for avoiding an annotation digest on ordinary entry polls.
    // It does not authorize rendering/editing; callers still validate payload.
    uint64_t legacy_conversion_original_token(const GpuPaintAuthorityModelVolumeKey& key,
        const std::shared_ptr<const TriangleMesh>& mesh) const;
    bool legacy_conversion_original_active(const GpuPaintAuthorityModelVolumeKey& key,
        const std::shared_ptr<const TriangleMesh>& mesh, uint64_t token) const;
    std::shared_ptr<const TriangleSelector::TriangleSplittingData> legacy_conversion_original(
        const GpuPaintAuthorityModelVolumeKey& key,
        const std::shared_ptr<const TriangleMesh>& mesh, uint64_t original_token) const;
    bool remember_legacy_conversion_directions(uint64_t project, uint64_t object,
        const std::map<size_t, uint64_t>& transitions,
        const std::map<size_t, std::pair<size_t, uint64_t>>& predecessors);
    bool legacy_conversion_directions(const GpuPaintAuthorityModelVolumeKey& key,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& page_owner, size_t active,
        std::map<size_t, uint64_t>& transitions,
        std::map<size_t, std::pair<size_t, uint64_t>>& predecessors) const;
    bool set_legacy_conversion_original_selector(const GpuPaintAuthorityModelVolumeKey& key,
        const std::shared_ptr<const TriangleMesh>& mesh, uint64_t original_token,
        std::shared_ptr<TriangleSelector> selector);
    std::shared_ptr<TriangleSelector> take_legacy_conversion_original_selector(
        const GpuPaintAuthorityModelVolumeKey& key,
        const std::shared_ptr<const TriangleMesh>& mesh, uint64_t original_token);
    // Only after a verified application snapshot restore with no live painter:
    // retire a mismatching, history-free import derivative. Preserve compact
    // conversion receipts; native edit history and unpublished values refuse.
    std::optional<GpuPaintAuthorityModelVolumeKey> retire_legacy_conversion_seed_after_restore(
        uint64_t project, uint64_t object, uint64_t volume,
        const std::shared_ptr<const TriangleMesh>& mesh, uint64_t loaded_token);
    std::vector<size_t> legacy_conversion_retention_targets() const;
    void legacy_conversion_snapshot_taken(const std::vector<UndoRedo::Snapshot>& snapshots,
        size_t previous_active, size_t new_active);
    // Retire a removed future/GC proof, retaining only the explicitly selected
    // original CPU route when Undo already restored it. Never reconstruct edges.
    void prune_legacy_conversion_history(const std::vector<UndoRedo::Snapshot>& snapshots);

    // Sorted ascending volume ids that currently hold an authority obligation.
    // Save/slice admission uses this to locate the owning ModelObject without
    // consulting the live canvas selection, which may legitimately be empty or
    // changed when a consumer starts.
    std::vector<uint64_t> authority_volume_ids() const;

    GpuPaintAuthorityProjectStatus reset_project(
        uint64_t project_identity,
        GpuPaintAuthorityProjectReport& out_report);
    // Preferences CPU mode retires working owners, retaining compact conversion
    // boundaries needed by application Undo/Redo and exact-original reentry.
    bool retire_native_owners(uint64_t project_identity) noexcept;
    GpuPaintAuthorityProjectStatus clear_project(
        uint64_t expected_project_identity,
        GpuPaintAuthorityProjectReport& out_report);

    GpuPaintAuthorityProjectStatus claim(
        const GpuPaintAuthorityProjectClaim& request,
        GpuPaintAuthorityProjectReport& out_report);

    // Atomically claims a new obligation and installs the complete canonical
    // structural Store for the same revision/identity. The owner contains no
    // GL names and is therefore the project-lifetime source of truth across
    // selection and gizmo teardown. Every allocating copy is made against
    // private registry/map candidates; publication is two noexcept swaps.
    // A plain claim() remains available for Legacy/diagnostic callers, but an
    // Authority runtime must use this method before crossing its Store CAS.
    GpuPaintAuthorityProjectStatus claim_canonical_store(
        const GpuPaintAuthorityProjectClaim& request,
        const GpuPaintSparseHierarchyStoreOwner& canonical_store,
        GpuPaintAuthorityProjectReport& out_report);
    // Binds a complete sealed Page candidate to the current CPU-only Page
    // owner without constructing a Store. The candidate supplies the exact
    // compatibility identity; immutable owner equality supplies Page freshness.
    GpuPaintAuthorityProjectStatus claim_canonical_page(
        const GpuPaintAuthorityProjectClaim& request,
        std::shared_ptr<GpuPaintCanonicalStoreOwner> page_owner,
        const GpuPaintCanonicalPageBaseline& baseline,
        const GpuPaintHierarchyCompatibilityCandidate& candidate,
        GpuPaintAuthorityProjectReport& out_report,
        uint64_t current_annotation_token = 0u);
    // A selection Store is a verified derivative of this current Page value,
    // not an independent history owner. Keep its Page owner/checkpoints durable.
    // Historical claims require the exact previously Published target receipt
    // and the loaded Model annotation token; ordinary claims stay monotonic.
    GpuPaintAuthorityProjectStatus claim_canonical_page_projection(
        const GpuPaintAuthorityProjectClaim& request,
        std::shared_ptr<GpuPaintCanonicalStoreOwner> page_owner,
        const GpuPaintCanonicalPageBaseline& baseline,
        const GpuPaintSparseHierarchyStoreOwner& projected_store,
        const GpuPaintHierarchyCompatibilityCandidate& candidate,
        uint64_t current_annotation_token,
        GpuPaintAuthorityProjectReport& out_report,
        const GpuPaintPageStoreProjectionWitness* projection_witness = nullptr);
    GpuPaintAuthorityProjectStatus publish(
        const GpuPaintAuthorityProjectPublication& request,
        GpuPaintAuthorityProjectReport& out_report);

    // O(1) lookup of the receipt at the canonical Store cursor or its single
    // adjacent Undo/Redo state. Missing receipts (notably the first inherited
    // Legacy baseline) return NotApplicable and leave out_receipt unchanged.
    GpuPaintAuthorityProjectStatus compatibility_history_receipt(
        const GpuPaintAuthorityModelVolumeKey& current,
        GpuPaintAuthorityCompatibilityHistoryPosition position,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Bounded fallback lookup across the retained Store horizon. A zero
    // annotation_token ignores that field. Repeated matching states are
    // rejected rather than selected arbitrarily. out_history_index is the
    // state index in [0, undo_depth + redo_depth].
    GpuPaintAuthorityProjectStatus find_compatibility_history_receipt(
        const GpuPaintAuthorityModelVolumeKey& current,
        const SurfacePaintSparseStructuralIdentity& target_identity,
        uint64_t annotation_token,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        size_t& out_history_index,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Failure-atomic History publication. replayed_store must be exactly one
    // Undo or Redo from the registry's canonical Store. The target receipt is
    // selected at the old cursor, checked against the loaded annotation token,
    // rebased to replayed_store.revision(), and installed into the core
    // authority record together with the replayed canonical Store. No large
    // compatibility plan or selector is constructed by this operation.
    GpuPaintAuthorityProjectStatus advance_compatibility_history(
        const GpuPaintAuthorityModelVolumeKey& current,
        GpuPaintAuthorityCompatibilityHistoryPosition direction,
        const GpuPaintSparseHierarchyStoreOwner& replayed_store,
        uint64_t loaded_annotation_token,
        GpuPaintAuthorityCompatibilityHistoryReuse& out_reuse,
        GpuPaintAuthorityProjectReport& out_report);
    GpuPaintAuthorityProjectStatus demote_legacy(
        const GpuPaintAuthorityProjectClaim& expected_current,
        GpuPaintAuthorityProjectReport& out_report);
    GpuPaintAuthorityProjectStatus remove_volume(
        const GpuPaintAuthorityModelVolumeKey& expected_current,
        GpuPaintAuthorityProjectReport& out_report);

    // Reconciles the process-lifetime registry with a sorted, strictly unique
    // list of every live model-part volume in the current project. Only
    // records whose volume_id disappeared are removed. A surviving volume_id
    // with a different object_id or mesh_hash is identity drift, not deletion,
    // and rejects the entire operation before any state changes. All map/core
    // allocation is performed on private candidates and the two candidates
    // are published through noexcept swaps, so failure is atomic.
    GpuPaintAuthorityProjectStatus reconcile_live_model_keys(
        uint64_t expected_project_identity,
        const std::vector<GpuPaintAuthorityModelVolumeKey>& sorted_live_keys,
        GpuPaintAuthorityProjectReport& out_report);

    // Explicitly forgets an authority record when the caller knows a model
    // volume is being removed or its mesh is being replaced. The current mesh
    // hash is deliberately not an argument: the method verifies project,
    // object and volume identity, then uses the stored pre-replacement mesh
    // hash to remove the core record. This prevents an already-replaced mesh
    // from making a legitimate demotion impossible.
    GpuPaintAuthorityProjectStatus forget_volume(
        uint64_t expected_project_identity,
        uint64_t expected_object_id,
        uint64_t volume_id,
        GpuPaintAuthorityProjectReport& out_report);

    // Legacy migration escape hatch only. Volumes with a durable canonical
    // Store are always rejected: selection/Phase1 loss must call
    // restore_canonical_store(), because annotation decode cannot reconstruct
    // retained structural history and its authority epoch. A separate project
    // reload importer may start a new epoch from a proven canonical
    // split_sides=3 annotation; this live-runtime escape hatch may not. For an
    // older claim-only record, an exact Published annotation may be released
    // so it can be the Legacy baseline for a new runtime Store. A
    // PublicationRequired record or any project/object/mesh/token mismatch is
    // rejected without mutation. This method never resets project identity;
    // only the Plater lifecycle may perform that transition. Legacy records
    // are simply removed because they carry no publication obligation.
    GpuPaintAuthorityProjectStatus release_for_runtime_reseed(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint64_t current_annotation_token,
        GpuPaintAuthorityProjectReport& out_report);

    // Failure-atomic deep restore of the exact project-owned Store. The
    // expected tuple is supplied by freshly rebuilt Phase-0/Phase-1 resources;
    // no facet summary or compatibility annotation is decoded here. Restore
    // is admitted only for Published and only when the live annotation token
    // still equals that publication. This prevents Model undo/redo from
    // pairing an older persisted annotation with a newer retained Store. A
    // successful result is therefore sufficient to install the returned
    // structural Store for interactive use without rebuilding its large
    // compatibility projection. Save/slice admission remains independently
    // strict and may materialize that derived projection on demand.
    GpuPaintAuthorityProjectStatus restore_canonical_store(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint32_t expected_facet_count,
        uint64_t expected_mesh_revision,
        uint64_t expected_domain_revision,
        uint64_t current_annotation_token,
        GpuPaintSparseHierarchyStoreOwner& out_store,
        GpuPaintAuthorityProjectReport& out_report) const;

    // O(1) Page-only runtime lease. The current immutable value, geometry,
    // Published receipt and live annotation token must all match exactly.
    // No Store projection or annotation decode is performed. Outputs are only
    // assigned on Ready; Store-backed/claim-only records return NotApplicable.
    GpuPaintAuthorityProjectStatus lease_canonical_page_for_painter(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint32_t expected_facet_count,
        uint64_t expected_mesh_revision,
        uint64_t expected_domain_revision,
        uint64_t current_annotation_token,
        std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
        GpuPaintCanonicalPageBaseline& out_baseline,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        GpuPaintAuthorityProjectReport& out_report) const;

    // A scene display already owns this exact immutable Page. Revalidate its
    // owner and complete baseline against the current Published receipt without
    // requiring a CPU Store or decoding the annotation. The caller separately
    // fences the live annotation timestamp and geometry/context identity.
    // Assign out_receipt only on Ready; a stale history value fails closed.
    GpuPaintAuthorityProjectStatus lease_canonical_page_for_scene_render(
        const GpuPaintAuthorityModelVolumeKey& current,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_owner,
        const GpuPaintCanonicalPageBaseline& expected_baseline,
        uint64_t current_annotation_token,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        GpuPaintAuthorityProjectReport& out_report) const;

    // O(1) reuse of an already Published CPU Store through its exact immutable
    // StoreProjection display. The owner must still hold this complete baseline,
    // and its sealed Store receipt must share the durable hierarchy owner. No
    // Store/snapshot copy, annotation hash or Page-authority upgrade is performed.
    // The caller additionally fences live mesh identity and annotation timestamp.
    // This also accepts legacy-import publications without a topology receipt.
    GpuPaintAuthorityProjectStatus verify_published_store_projection(
        const GpuPaintAuthorityModelVolumeKey& current,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_owner,
        const GpuPaintCanonicalPageBaseline& expected_baseline,
        uint64_t current_annotation_token,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Same exact Page lease while the Model annotation differs from Published.
    // This permits private application-history reconciliation only; the result
    // remains AnnotationMismatch and is not save/slice or publication admission.
    GpuPaintAuthorityProjectStatus lease_canonical_page_for_history_reconcile(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint32_t expected_facet_count,
        uint64_t expected_mesh_revision,
        uint64_t expected_domain_revision,
        uint64_t current_annotation_token,
        std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
        GpuPaintCanonicalPageBaseline& out_baseline,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Bounded weak checkpoints never extend the Page owner's retained history.
    // A historical lease only names an exact previously published value; the
    // caller must still preflight that target against the owner's live epoch.
    GpuPaintAuthorityProjectStatus lease_published_page_checkpoint_for_painter(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint32_t expected_facet_count, uint64_t expected_mesh_revision,
        uint64_t expected_domain_revision, uint64_t current_annotation_token,
        std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
        std::shared_ptr<const GpuPaintCanonicalStoreValue>& out_target,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Model's annotation predecessor has a different purpose from choosing a
    // history target. Prefer the actual current Published record when its token
    // matches Model, resolving only that record's complete retained source proof.
    // A different token still requires the unique historical-checkpoint lease.
    // This never marks a newer, unpublished Page as Published.
    GpuPaintAuthorityProjectStatus lease_published_page_predecessor_for_painter(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint32_t expected_facet_count, uint64_t expected_mesh_revision,
        uint64_t expected_domain_revision, uint64_t current_annotation_token,
        std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
        std::shared_ptr<const GpuPaintCanonicalStoreValue>& out_target,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        GpuPaintAuthorityProjectReport& out_report) const;

    // The exact current publication and the verified source annotation can
    // outlive their Pages. The requested Page must independently remain in history;
    // this never leases an evicted Page or satisfies a publication barrier.
    GpuPaintAuthorityProjectStatus lease_published_annotation_for_history(
        const GpuPaintAuthorityModelVolumeKey& current,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_owner,
        const GpuPaintCanonicalPageBaseline& target,
        uint64_t current_annotation_token,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Revalidate one explicitly selected Published source, including immutable
    // control blocks, receipt and retained history. Equal annotation tokens on
    // other checkpoints neither select nor disqualify this exact source.
    GpuPaintAuthorityProjectStatus lease_exact_published_page_checkpoint_for_painter(
        const GpuPaintAuthorityModelVolumeKey& current,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_owner,
        const GpuPaintCanonicalPageBaseline& expected_baseline,
        uint64_t current_annotation_token,
        std::shared_ptr<const GpuPaintCanonicalStoreValue>& out_target,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Stage on a PRIVATE registry before committing the owner's epoch-guarded
    // history preflight, then swap that registry only after owner commit succeeds.
    // This restores a sealed published checkpoint, including its old revision;
    // it never admits arbitrary annotation-derived or hash-only Page values.
    GpuPaintAuthorityProjectStatus rebind_published_page_checkpoint_for_painter(
        const GpuPaintAuthorityModelVolumeKey& current,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_owner,
        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& checkpoint_target,
        const GpuPaintCanonicalPageBaseline& prepared_target_baseline,
        uint64_t current_annotation_token,
        GpuPaintAuthorityCompatibilityHistoryReuse& out_reuse,
        GpuPaintAuthorityProjectReport& out_report);

    // O(1) current-value lease with history omitted; never mutates authority.
    // Default mode admits only a pending Inherited overlay over legacy geometry.
    // Complete replacement renders every source root, including implicit colors.
    // Published replacement additionally requires the exact annotation token
    // from a live timestamp/Store-checked publication owner. Zero keeps the
    // previous pending-only contract; a mismatching token rejects stale display.
    // The registry supplies its proven mesh key without rescanning the mesh.
    // Model lifecycle reconciliation must remove/reconcile replaced geometry.
    GpuPaintAuthorityProjectStatus lease_canonical_store_for_scene_render(
        uint64_t project_identity,
        uint64_t object_id,
        uint64_t volume_id,
        uint32_t expected_facet_count,
        GpuPaintAuthorityModelVolumeKey& out_key,
        GpuPaintSparseHierarchyStoreOwner& out_store,
        GpuPaintAuthorityProjectReport& out_report,
        bool replace_complete_value = false,
        uint64_t current_annotation_token = 0u) const;

    // Publication validates a complete value, regardless of its default state.
    // This does not depend on the renderer's partial/full replacement mode.
    // History is omitted; Published returns NotApplicable with its exact proof
    // so a repeated handoff can be recognized without decoding the annotation.
    GpuPaintAuthorityProjectStatus lease_canonical_store_for_compatibility_publication(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint32_t expected_facet_count,
        uint64_t expected_mesh_revision,
        uint64_t expected_domain_revision,
        GpuPaintSparseHierarchyStoreOwner& out_store,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Deep-copies the same exact Published Store for application-history
    // reconciliation when, and only when, the live annotation token differs
    // from its publication. All project/object/volume/mesh/facet/revision and
    // Store-identity checks remain identical to restore_canonical_store().
    // The caller must search this retained Store's bounded undo/redo horizon
    // and publish a uniquely matching state on a private registry; this API
    // never decodes annotation data or mutates the live record.
    GpuPaintAuthorityProjectStatus
    restore_canonical_store_for_history_reconcile(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint32_t expected_facet_count,
        uint64_t expected_mesh_revision,
        uint64_t expected_domain_revision,
        uint64_t current_annotation_token,
        GpuPaintSparseHierarchyStoreOwner& out_store,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Restores the exact project-owned structural Store while its compatibility
    // annotation is still PublicationRequired. This is an interactive runtime
    // continuation path only: it deliberately does not turn the record into a
    // Published one and therefore cannot make save/slice admission succeed.
    // The retained Store identity, geometry identity and revision must still
    // match exactly; the live annotation token is not compared because that
    // annotation is, by definition, the preceding compatibility revision.
    GpuPaintAuthorityProjectStatus
    restore_canonical_store_for_pending_publication(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint32_t expected_facet_count,
        uint64_t expected_mesh_revision,
        uint64_t expected_domain_revision,
        GpuPaintSparseHierarchyStoreOwner& out_store,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Capture only from Plater's real pre-GC application navigation and its
    // retained pre-restore seed. Callers also prove no live/pending producer or
    // other protected Page owner before resource replacement. Failure is atomic.
    GpuPaintAuthorityProjectStatus capture_imported_snapshot_navigation(
        const GpuPaintAuthorityModelVolumeKey& current, uint32_t expected_facet_count,
        uint64_t expected_mesh_revision, uint64_t expected_domain_revision,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& runtime_seed,
        const GpuPaintApplicationHistoryNavigation& navigation, size_t observed_target,
        uint64_t target_annotation_token, uint64_t target_annotation_epoch,
        std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation>& out_context,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Recheck the immutable issued lease; remove the old derived import only
    // from a private Registry copy. Native Page/Store history is never retired.
    GpuPaintAuthorityProjectStatus prepare_imported_snapshot_reseed(
        const GpuPaintAuthorityModelVolumeKey& current, uint32_t expected_facet_count,
        uint64_t expected_mesh_revision, uint64_t expected_domain_revision,
        const std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation>& context,
        size_t observed_target, uint64_t target_annotation_token, uint64_t target_annotation_epoch,
        std::unique_ptr<GpuPaintAuthorityProjectRegistry>& out_registry,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Builds a full-model observation without requiring a live painter Store.
    // For a registered authority volume, Store revision/identity are copied
    // from the durable publication record while mesh_hash and annotation_token
    // remain current Model-derived inputs. For an unregistered legacy volume,
    // the Store fields remain default and NotApplicable is returned. Failure
    // leaves out_observation unchanged.
    GpuPaintAuthorityProjectStatus observe_volume(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint64_t current_annotation_token,
        bool has_pending_work,
        GpuPaintAuthorityProjectObservation& out_observation,
        GpuPaintAuthorityProjectReport& out_report) const;

    // Allocation-free per-volume admission for interactive display/stroke
    // entry. This validates the project/object/mesh owner, Published route,
    // exact Store and annotation identity, and the durable canonical Store
    // tuple without requiring observations for unrelated volumes. Failure
    // leaves out_token unchanged.
    GpuPaintAuthorityProjectStatus admit_volume(
        const GpuPaintAuthorityProjectObservation& observation,
        SurfacePaintAuthorityAdmissionToken& out_token,
        GpuPaintAuthorityProjectReport& out_report) const;

    GpuPaintAuthorityProjectStatus admit_all(
        uint64_t expected_project_identity,
        const std::vector<GpuPaintAuthorityProjectObservation>& observations,
        std::vector<SurfacePaintAuthorityAdmissionToken>& out_tokens,
        GpuPaintAuthorityProjectReport& out_report) const;

private:
    enum class RestoreMode : uint8_t {
        PublishedExact = 0,
        PublishedHistory,
        PendingPublication,
        SceneRender,
        SceneReplacement,
        CompatibilityPublication
    };

    struct VolumeOwner {
        uint64_t object_id = kGpuPaintAuthorityInvalidObjectId;
        uint64_t mesh_hash = 0u;
        // CPU-only durable value. optional keeps the old claim-only API usable
        // for rollout diagnostics while Authority production paths require an
        // engaged, exact value through claim_canonical_store().
        std::optional<GpuPaintSparseHierarchyStoreOwner> canonical_store;
        // A weak immutable value proof avoids pinning an obsolete raw archive
        // after cold adoption or history eviction. The durable Page owner keeps
        // its current value and bounded history; any value change fails closed.
        std::shared_ptr<GpuPaintCanonicalStoreOwner> canonical_page_owner;
        std::weak_ptr<const GpuPaintCanonicalStoreValue> canonical_page_value;
        SurfacePaintSparseStructuralIdentity canonical_page_identity;
        struct PageProof {
            uint32_t version = 0u, root_count = 0u;
            bool origin_checkpoint = false;
            SurfacePaintRevision revision;
            GpuPaintPageSemanticIdentityV2 semantic_identity;
            SurfacePaintState default_state = SurfacePaintState::Unpainted;
            std::weak_ptr<const void> archive, canonical_source, semantic_tree;
        } canonical_page_proof;
        struct PageCheckpoint {
            std::weak_ptr<const GpuPaintCanonicalStoreValue> value;
            GpuPaintAuthorityCompatibilityReceipt receipt;
            bool origin_checkpoint = false;
            // CPU projection/cold adoption may replace the weak value object.
            // Retain only its immutable source/control-block proof, not pages.
            PageProof proof;
        };
        std::vector<PageCheckpoint> page_checkpoints;

        // Model can reference the imported annotation after its Page has
        // left history. This seal never leases a Page or pins its archive.
        struct SourceAnnotation {
            std::weak_ptr<const void> source;
            GpuPaintAuthorityCompatibilityReceipt receipt;
        };
        std::shared_ptr<const SourceAnnotation> source_annotation;

        // One optional receipt per retained structural state. With H retained
        // transactions this vector has H + 1 slots and cursor equals the
        // canonical Store's undo_depth(). Slots stay empty until exact
        // compatibility publication; this is how a Legacy baseline is
        // represented without manufacturing a proof.
        std::vector<std::optional<GpuPaintAuthorityCompatibilityReceipt>>
            compatibility_history;
        size_t compatibility_history_cursor = 0u;
    };

    struct LegacyConversionReceipt {
        GpuPaintLegacyConversionBoundary boundary;
        std::shared_ptr<const TriangleSelector::TriangleSplittingData> original;
        std::optional<VolumeOwner> suspended_owner;
        std::optional<SurfacePaintAuthorityObligationRecord> suspended_record;
        GpuPaintCanonicalPageHistorySnapshot suspended_history;
        std::map<size_t, uint64_t> transitions;
        std::map<size_t, std::pair<size_t, uint64_t>> predecessors;
        std::shared_ptr<TriangleSelector> prepared_original_selector;
    };

    GpuPaintAuthorityProjectStatus claim_canonical_page_impl(
        const GpuPaintAuthorityProjectClaim& request,
        std::shared_ptr<GpuPaintCanonicalStoreOwner> page_owner,
        const GpuPaintCanonicalPageBaseline& baseline,
        const GpuPaintHierarchyCompatibilityCandidate& candidate,
        const GpuPaintSparseHierarchyStoreOwner* projected_store,
        const GpuPaintPageStoreProjectionWitness* projection_witness,
        uint64_t current_annotation_token,
        GpuPaintAuthorityProjectReport& out_report);

    SurfacePaintAuthorityObligationStatus validate_imported_snapshot_seed(
        const GpuPaintAuthorityModelVolumeKey& current, uint32_t expected_facet_count,
        uint64_t expected_mesh_revision, uint64_t expected_domain_revision,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& seed,
        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& value,
        SurfacePaintAuthorityObligationRecord& out_record) const;

    static bool page_proof_matches(const VolumeOwner::PageProof& proof,
        const GpuPaintCanonicalPageBaseline& baseline,
        const SurfacePaintSparseStructuralIdentity& identity) noexcept;
    static SurfacePaintAuthorityObligationStatus resolve_retained_page_proof(
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
        const std::weak_ptr<const GpuPaintCanonicalStoreValue>& original,
        const VolumeOwner::PageProof& proof,
        const SurfacePaintSparseStructuralIdentity& identity,
        std::shared_ptr<const GpuPaintCanonicalStoreValue>& out_value);
    static bool retained_published_page_matches(
        const VolumeOwner& owner, const GpuPaintAuthorityModelVolumeKey& key,
        uint32_t facet_count, const SurfacePaintAuthorityObligationRecord& record,
        SurfacePaintAuthorityObligationStatus* out_failure = nullptr);
    static const GpuPaintAuthorityCompatibilityReceipt* source_annotation_for_history(
        const VolumeOwner& owner, const GpuPaintAuthorityModelVolumeKey& key,
        const GpuPaintCanonicalPageBaseline& target, uint64_t annotation_token);
    static SurfacePaintAuthorityObligationStatus prepare_page_history_claim(
        const VolumeOwner& owner, const GpuPaintAuthorityModelVolumeKey& key,
        const SurfacePaintAuthorityObligationRecord& previous_record,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& page_owner,
        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& current_value,
        const GpuPaintCanonicalPageBaseline& baseline, uint64_t current_annotation_token,
        GpuPaintCanonicalPageHistorySnapshot& out_snapshot);
    bool valid_key(const GpuPaintAuthorityModelVolumeKey& key) const;
    static bool valid_compatibility_receipt(
        const GpuPaintAuthorityModelVolumeKey& key,
        uint32_t expected_facet_count,
        const GpuPaintAuthorityCompatibilityReceipt& receipt);
    static bool compatibility_receipts_equal(
        const GpuPaintAuthorityCompatibilityReceipt& lhs,
        const GpuPaintAuthorityCompatibilityReceipt& rhs);
    static void remember_page_checkpoint(VolumeOwner& owner, const GpuPaintAuthorityCompatibilityReceipt& receipt);
    static bool compatibility_history_aligned(const VolumeOwner& owner);
    static bool canonical_page_matches(const VolumeOwner& owner,
        const SurfacePaintRevision& revision,
        const SurfacePaintSparseStructuralIdentity& identity) noexcept;
    static void reset_compatibility_history(
        VolumeOwner& owner,
        const GpuPaintSparseHierarchyStoreOwner& canonical_store);
    static void reconcile_compatibility_history(
        VolumeOwner& owner,
        const GpuPaintSparseHierarchyStoreOwner& canonical_store);
    static bool rebase_compatibility_receipt(
        const GpuPaintAuthorityModelVolumeKey& key,
        const GpuPaintSparseHierarchyStoreOwner& canonical_store,
        const GpuPaintAuthorityCompatibilityReceipt& receipt,
        SurfacePaintCompatibilityBarrierToken& out_barrier);
    GpuPaintAuthorityProjectStatus map_core_status(
        SurfacePaintAuthorityObligationStatus core,
        GpuPaintAuthorityProjectReport& report) const;
    GpuPaintAuthorityProjectStatus lease_published_page_checkpoint_impl(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint32_t expected_facet_count, uint64_t expected_mesh_revision,
        uint64_t expected_domain_revision, uint64_t current_annotation_token,
        const GpuPaintCanonicalPageBaseline* exact_baseline,
        std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
        std::shared_ptr<const GpuPaintCanonicalStoreValue>& out_target,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        GpuPaintAuthorityProjectReport& out_report) const;
    GpuPaintAuthorityProjectStatus lease_canonical_page_impl(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint32_t expected_facet_count,
        uint64_t expected_mesh_revision,
        uint64_t expected_domain_revision,
        uint64_t current_annotation_token,
        bool history_reconcile,
        std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
        GpuPaintCanonicalPageBaseline& out_baseline,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        GpuPaintAuthorityProjectReport& out_report) const;
    GpuPaintAuthorityProjectStatus restore_canonical_store_impl(
        const GpuPaintAuthorityModelVolumeKey& current,
        uint32_t expected_facet_count,
        uint64_t expected_mesh_revision,
        uint64_t expected_domain_revision,
        uint64_t current_annotation_token,
        RestoreMode mode,
        GpuPaintSparseHierarchyStoreOwner& out_store,
        GpuPaintAuthorityProjectReport& out_report) const;

    GpuPaintAnnotationTarget m_annotation_target;
    std::thread::id m_owner_thread;
    uint64_t m_project_identity = kGpuPaintAuthorityInvalidProjectIdentity;
    SurfacePaintAuthorityObligationRegistry m_registry;
    std::map<uint64_t, VolumeOwner> m_volume_owners;
    std::map<uint64_t, LegacyConversionReceipt> m_legacy_conversions;
};

inline void swap(GpuPaintAuthorityProjectRegistry& lhs,
                 GpuPaintAuthorityProjectRegistry& rhs) noexcept
{
    lhs.swap(rhs);
}

// Process-lifetime owner used by the eventual Plater integration. Tests should
// instantiate the class directly so independent cases cannot share state.
// Each annotation owns a partition with the original volume IDs and core
// obligation semantics. A key from another partition is always rejected.
GpuPaintAuthorityProjectRegistry& gpu_paint_authority_project_registry(
    GpuPaintAnnotationTarget target = GpuPaintAnnotationTarget::MmuSegmentation);
void gpu_paint_reset_project_registries(uint64_t project_identity);
void gpu_paint_clear_project_registries(uint64_t project_identity);
void gpu_paint_retire_project_native_owners(uint64_t project_identity) noexcept;

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GUI_GpuPaintAuthorityProjectRegistry_hpp_
