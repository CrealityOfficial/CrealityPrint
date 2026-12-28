#ifndef slic3r_GUI_CanonicalStoreValue_hpp_
#define slic3r_GUI_CanonicalStoreValue_hpp_

#include "CanonicalPageReceipt.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <functional>
#include <mutex>
#include <vector>

namespace Slic3r::GUI {

inline constexpr uint32_t kGpuPaintCanonicalStoreValueVersion = 1u;
inline constexpr uint32_t kGpuPaintCanonicalPageBaselineVersion = 1u;
inline constexpr size_t kGpuPaintCanonicalStoreShadowHistoryHorizon = 8u;
// Budget for incremental history retained in addition to the mandatory
// current Page owner. Shared root/page blocks are counted once. This cap does
// not reserve memory or override the global dynamic host-memory ledger and
// low-memory checks. A large current value is never evicted.
inline constexpr uint64_t kGpuPaintCanonicalStoreShadowRetainedBudgetBytes =
    3ull * 1024ull * 1024ull * 1024ull;

enum class GpuPaintCanonicalStoreValueKind : uint8_t {
    Empty = 0,
    ImplicitDefaultPage,
    StoreProjection,
    TerminalWorkingCandidate,
    TerminalWorking
};

enum class GpuPaintCanonicalStoreHistoryDirection : uint8_t {
    Current = 0,
    Undo,
    Redo
};

enum class GpuPaintCanonicalStoreProjectionStatus : uint8_t {
    Empty = 0,
    Pending,
    Ready,
    Adopted,
    Cancelled,
    Rejected,
    Stale
};

enum class GpuPaintCanonicalStoreShadowStatus : uint8_t {
    InvalidInput = 0,
    Seeded,
    Published,
    ReseededAfterGap,
    HistoryPrepared,
    HistorySwitched,
    RepresentationUpgraded,
    NoChange,
    Stale,
    MissingHistory,
    IdentityMismatch,
    AuthorityCircuitBroken,
    AllocationFailed
};

enum GpuPaintCanonicalPageAuthorityFailure : uint64_t {
    GpuPaintCanonicalPageAuthorityFailureNone = 0u,
    GpuPaintCanonicalPageAuthorityFailureSemanticMismatch = 1ull << 0u,
    GpuPaintCanonicalPageAuthorityFailureReceiptRejected = 1ull << 1u,
    GpuPaintCanonicalPageAuthorityFailureOwnerRejected = 1ull << 2u
};

struct GpuPaintCanonicalStoreShadowReport;
class GpuPaintCanonicalStorePublicationToken;
class GpuPaintCanonicalStoreOwner;

enum class GpuPaintCanonicalStoreColdHistoryStatus : uint8_t {
    Pending, Ready, Cancelled, Rejected, Stale
};

struct GpuPaintCanonicalStoreColdHistoryReport {
    GpuPaintCanonicalStoreColdHistoryStatus status = GpuPaintCanonicalStoreColdHistoryStatus::Rejected;
    const char* reason = "not_started";
    bool retryable = false;
    bool source_page_bytes_known = false;
    uint64_t source_page_bytes = 0u, cold_page_bytes = 0u;
    uint64_t page_estimate_reduction_bytes = 0u, disk_payload_bytes = 0u;
    // Owner estimates, not measured allocation peaks or process memory.
    // The overlap sum double-counts shared metadata and excludes worker scratch.
    uint64_t graph_overlap_estimate_bytes = 0u;
    uint64_t host_retained_estimate_bytes = 0u, elapsed_us = 0u;
};

// The GUI handle cancels its independently owned worker when released. A
// cancelled worker keeps its slot and allocation charges until real retirement.
class GpuPaintCanonicalStoreColdHistoryPreparation {
public:
    ~GpuPaintCanonicalStoreColdHistoryPreparation();
    void cancel(const char* reason = "consumer_cancelled") noexcept;
    // Observing retirement never keeps the worker or its frozen Page graph alive.
    std::weak_ptr<const void> retirement_slot() const noexcept;
private:
    friend class GpuPaintCanonicalStoreOwner;
    friend class GpuPaintCanonicalPageBatch;
    struct Task;
    std::shared_ptr<Task> m_task;
};

const char* gpu_paint_canonical_store_shadow_status_name(
    GpuPaintCanonicalStoreShadowStatus status) noexcept;
const char* gpu_paint_canonical_store_projection_status_name(
    GpuPaintCanonicalStoreProjectionStatus status) noexcept;
void gpu_paint_log_canonical_store_shadow(
    const char* source,
    const SurfacePaintRevision& revision,
    const GpuPaintCanonicalStoreShadowReport& report) noexcept;

// Immutable logical Page/Store value. The receipt owner and Page semantic
// identity are mandatory; compatibility identity and CPU hierarchy are
// optional. A terminal value may therefore become current before legacy CPU
// projection exists.
// A validated terminal shadow contains the independently published target Store
// receipt. A Stage-3B pre-publication candidate instead retains only its exact
// baseline receipt and must never expose that baseline as the target CPU value;
// the later Store reconciliation upgrades it or trips the authority breaker.
class GpuPaintCanonicalStoreValue {
public:
    GpuPaintCanonicalStoreValue() = default;
    GpuPaintCanonicalStoreValue(const GpuPaintCanonicalStoreValue&) = default;
    GpuPaintCanonicalStoreValue& operator=(
        const GpuPaintCanonicalStoreValue&) = default;

    bool valid() const noexcept;
    bool matches(const SurfacePaintRevision& revision,
                 const SurfacePaintSparseStructuralIdentity& identity) const
        noexcept;
    bool matches(const SurfacePaintRevision& revision,
                 const GpuPaintPageSemanticIdentityV2& identity) const
        noexcept;

    uint32_t version() const noexcept { return m_version; }
    GpuPaintCanonicalStoreValueKind kind() const noexcept { return m_kind; }
    const SurfacePaintRevision& logical_revision() const noexcept
    {
        return m_logical_revision;
    }
    const SurfacePaintRevision& evidence_revision() const noexcept
    {
        return m_evidence_revision;
    }
    const SurfacePaintSparseStructuralIdentity& identity() const noexcept
    {
        return m_identity;
    }
    bool compatibility_identity_available() const noexcept
    {
        return m_compatibility_identity_available;
    }
    const GpuPaintPageSemanticIdentityV2& page_semantic_identity() const
        noexcept;
    uint32_t root_count() const noexcept { return m_root_count; }
    SurfacePaintState default_state() const noexcept { return m_default_state; }
    bool page_backed() const noexcept
    {
        return m_page_receipt != nullptr || m_direct_page_baseline != nullptr;
    }
    bool cpu_backed() const noexcept { return m_cpu_hierarchy != nullptr; }
    bool raw_exact() const noexcept { return m_raw_exact; }
    bool folded_semantic_exact() const noexcept
    {
        return m_folded_semantic_exact;
    }
    bool authority_eligible() const noexcept
    {
        return m_authority_eligible && valid();
    }
    const std::shared_ptr<const GpuPaintCanonicalPageReceipt>&
    page_receipt_owner() const noexcept
    {
        return m_page_receipt;
    }
    const std::shared_ptr<const SurfacePaintSparseHierarchy>&
    cpu_hierarchy_owner() const noexcept
    {
        return m_cpu_hierarchy;
    }

    // Immutable tuple consumed by the next GPU stroke. It deliberately owns
    // the Page archive and semantic tree; no CPU Store receipt is required.
    // The concrete tuple is declared below to keep value construction private.
    struct PageBaseline;
    PageBaseline page_baseline() const noexcept;

private:
    friend class GpuPaintCanonicalStoreOwner;

    uint32_t m_version = 0u;
    GpuPaintCanonicalStoreValueKind m_kind =
        GpuPaintCanonicalStoreValueKind::Empty;
    SurfacePaintRevision m_logical_revision;
    SurfacePaintRevision m_evidence_revision;
    SurfacePaintSparseStructuralIdentity m_identity;
    uint32_t m_root_count = 0u;
    SurfacePaintState m_default_state = SurfacePaintState::Unpainted;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> m_page_receipt;
    std::shared_ptr<const PageBaseline> m_direct_page_baseline;
    std::shared_ptr<const SurfacePaintSparseHierarchy> m_cpu_hierarchy;
    // Retained only for a background Page->Store compatibility projection.
    // It lets a GUI consumer adopt the already-built structural value without
    // reconstructing a model-sized Store from the hierarchy a second time.
    std::shared_ptr<const SurfacePaintSparseStructuralStore> m_cpu_store;
    bool m_raw_exact = false;
    bool m_folded_semantic_exact = false;
    bool m_authority_eligible = false;
    bool m_compatibility_identity_available = false;
};

// Runtime Page baseline. receipt may be null only for the trusted
// implicit-default first-stroke archive; archive/canonical_source remain the
// complete immutable owners in either case.
// compatibility_identity is optional metadata for legacy call sites and is
// never used to qualify the Page semantic identity.
struct GpuPaintCanonicalStoreValue::PageBaseline {
    static PageBaseline from_implicit_default(
        std::shared_ptr<const GpuPaintWorkingPageArchive> archive,
        const SurfacePaintRevision& revision) noexcept;
    static PageBaseline from_receipt(
        std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
        const SurfacePaintRevision& revision) noexcept;

    uint32_t version = 0u;
    SurfacePaintRevision revision;
    GpuPaintPageSemanticIdentityV2 semantic_identity;
    SurfacePaintSparseStructuralIdentity compatibility_identity;
    bool compatibility_identity_available = false;
    uint32_t root_count = 0u;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt;
    std::shared_ptr<const GpuPaintWorkingPageArchive> archive;
    std::shared_ptr<const CanonicalPageSource> canonical_source;
    bool page_authority = false;
    bool cpu_store_fallback_available = false;

    bool valid() const noexcept;
};

using GpuPaintCanonicalPageBaseline =
    GpuPaintCanonicalStoreValue::PageBaseline;

// Preparing may allocate a relabelled immutable value; commit is only a
// mutex-protected pointer/cursor swap and may run immediately before the
// already-proven no-throw structural Store swap.
class GpuPaintCanonicalStoreHistoryPreflight {
public:
    GpuPaintCanonicalStoreHistoryPreflight() = default;
    bool armed() const noexcept { return m_armed; }

private:
    friend class GpuPaintCanonicalStoreOwner;
    bool m_armed = false;
    uint64_t m_owner_epoch = 0u;
    size_t m_source_cursor = 0u;
    size_t m_target_cursor = 0u;
    GpuPaintCanonicalStoreHistoryDirection m_direction =
        GpuPaintCanonicalStoreHistoryDirection::Current;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> m_source;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> m_target;
};

// Bounded metadata-only view of the exact retained Page branch. Copying shared
// values never reads a Page, creates a CPU Store, or extends the owner's horizon.
class GpuPaintCanonicalPageHistorySnapshot {
public:
    using Values = SurfacePaintHostVector<std::shared_ptr<const GpuPaintCanonicalStoreValue>,
        SurfacePaintHostMemoryKind::Scratch>;
    const Values& values() const noexcept { return m_values; }
    size_t cursor() const noexcept { return m_cursor; }
private:
    friend class GpuPaintCanonicalStoreOwner;
    const GpuPaintCanonicalStoreOwner* m_owner = nullptr;
    uint64_t m_epoch = 0u;
    size_t m_cursor = 0u;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> m_current;
    Values m_values;
};
struct GpuPaintCanonicalStoreShadowReport {
    GpuPaintCanonicalStoreShadowStatus status =
        GpuPaintCanonicalStoreShadowStatus::InvalidInput;
    GpuPaintCanonicalStoreProjectionStatus projection_status =
        GpuPaintCanonicalStoreProjectionStatus::Empty;
    uint64_t source_commit_revision = 0u;
    uint64_t target_commit_revision = 0u;
    uint64_t logical_hash = 0u;
    size_t history_horizon = 0u;
    size_t history_size = 0u;
    size_t history_cursor = 0u;
    uint64_t retained_budget_bytes = 0u;
    uint64_t retained_page_estimate_bytes = 0u;
    uint64_t retained_accounting_us = 0u;
    bool retained_accounting_cache_hit = false;
    // Page accounting is owner based. Immutable payload blocks and root
    // directory pages shared by several archive revisions are charged once.
    uint64_t retained_archive_metadata_estimate_bytes = 0u;
    uint64_t retained_unique_page_block_estimate_bytes = 0u;
    uint64_t retained_unique_raw_page_block_estimate_bytes = 0u;
    uint64_t retained_unique_root_directory_estimate_bytes = 0u;
    uint64_t retained_canonical_source_estimate_bytes = 0u;
    uint64_t retained_current_page_estimate_bytes = 0u;
    uint64_t retained_cpu_projection_estimate_bytes = 0u;
    uint64_t history_page_estimate_bytes = 0u;
    uint64_t predecessor_incremental_page_estimate_bytes = 0u;
    uint64_t predecessor_preflight_required_bytes = 0u;
    size_t evicted_history_entries = 0u;
    bool retained_budget_exceeded_by_current = false;
    // The current Page value is never discarded to satisfy the history
    // budget. Publication preflight tells the caller whether keeping the old
    // current value as one usable undo predecessor also fits the budget.
    bool current_retained_unconditionally = true;
    bool predecessor_available = false;
    bool predecessor_retained = false;
    bool predecessor_fits_budget = false;
    bool predecessor_preflight_available = false;
    bool predecessor_preflight_fits_budget = false;
    bool page_owner_retained = false;
    bool cpu_owner_retained = false;
    bool raw_exact = false;
    bool folded_semantic_exact = false;
    bool history_gap = false;
    bool owner_first_prepared = false;
    bool owner_first_switched = false;
    bool history_page_owner_reused = false;
    bool authority_unchanged = true;
    bool authority_requested = false;
    bool authority_eligible = false;
    bool authority_published = false;
    bool page_authority_active = false;
    bool authority_circuit_broken = false;
    uint64_t authority_failure_mask = 0u;
    uint64_t authority_failure_commit_revision = 0u;
};

// Mutation-free publication decision after the candidate value has already
// been prepared. It deliberately does not reserve history or mutate it;
// the owner epoch lets a caller reject a stale decision before its atomic
// owner swap. A value larger than the budget may still become current, but it
// must not claim that an undo predecessor can be retained.
struct GpuPaintCanonicalStoreRetentionPreflight {
    bool valid = false;
    bool predecessor_available = false;
    bool predecessor_fits_budget = false;
    bool current_retained_unconditionally = true;
    uint64_t owner_epoch = 0u;
    uint64_t retained_budget_bytes = 0u;
    uint64_t candidate_page_estimate_bytes = 0u;
    uint64_t predecessor_incremental_page_estimate_bytes = 0u;
    uint64_t required_page_estimate_bytes = 0u;

private:
    friend class GpuPaintCanonicalStoreOwner;
    std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation> m_cold_history;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> m_receipt;
    SurfacePaintRevision m_target_revision;
    GpuPaintPageSemanticIdentityV2 m_target_page_identity;
};

// Short-lived rollback token for the Page owner publication window. It copies
// only shared_ptr metadata (at most the bounded history horizon), never Page
// payloads. A rejected renderer hand-off can therefore restore the exact
// owner cursor/redo branch without routing through public Undo.
class GpuPaintCanonicalStorePublicationToken {
public:
    GpuPaintCanonicalStorePublicationToken() = default;
    GpuPaintCanonicalStorePublicationToken(
        const GpuPaintCanonicalStorePublicationToken&) = delete;
    GpuPaintCanonicalStorePublicationToken& operator=(
        const GpuPaintCanonicalStorePublicationToken&) = delete;
    GpuPaintCanonicalStorePublicationToken(
        GpuPaintCanonicalStorePublicationToken&& other) noexcept;
    GpuPaintCanonicalStorePublicationToken& operator=(
        GpuPaintCanonicalStorePublicationToken&& other) noexcept;

    bool armed() const noexcept { return m_armed; }

private:
    friend class GpuPaintCanonicalStoreOwner;
    struct HistoryEntry {
        std::shared_ptr<const GpuPaintCanonicalStoreValue> before;
        std::shared_ptr<const GpuPaintCanonicalStoreValue> after;
        uint64_t stroke_id = 0u;
    };

    bool m_armed = false;
    const GpuPaintCanonicalStoreOwner* m_owner = nullptr;
    uint64_t m_published_epoch = 0u;
    size_t m_previous_cursor = 0u;
    size_t m_previous_horizon = 0u;
    bool m_previous_circuit_broken = false;
    uint64_t m_previous_failure_mask = 0u;
    uint64_t m_previous_failure_commit_revision = 0u;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> m_previous_current;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> m_published_current;
    std::vector<HistoryEntry> m_previous_history;
};

// Thread-safe canonical owner. Terminal validation runs detached while
// StoreProjection observation and history navigation run on the owner thread.
    // Stage 3 may promote an independently proved qualified terminal page
    // candidate before the CPU Store exists, then upgrade it with the detached
    // Store comparison. All cross-thread publication is limited to immutable
    // shared owners and never touches GL or mutates product structural history.
class GpuPaintCanonicalStoreOwner {
    friend class GpuPaintCanonicalPageBatch;
public:
    GpuPaintCanonicalStoreOwner() = default;
    ~GpuPaintCanonicalStoreOwner();
    GpuPaintCanonicalStoreOwner(const GpuPaintCanonicalStoreOwner&) = delete;
    GpuPaintCanonicalStoreOwner& operator=(
        const GpuPaintCanonicalStoreOwner&) = delete;

    GpuPaintCanonicalStoreShadowStatus seed_page_baseline(
        const GpuPaintCanonicalPageBaseline& baseline,
        size_t structural_history_horizon,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    // Projection seed/publication retain the renderer's exact immutable
    // receipt, including when reopening from a durable CPU Store.
    GpuPaintCanonicalStoreShadowStatus seed_store_projection(
        std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
        const SurfacePaintRevision& current_revision,
        const SurfacePaintSparseStructuralIdentity& current_identity,
        std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy,
        size_t structural_history_horizon,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    // Retain the renderer's exact immutable receipt. Copying it breaks the
    // Page baseline ownership tuple used when a restored Store starts a stroke.
    GpuPaintCanonicalStoreShadowStatus publish_store_projection_shadow(
        std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
        const SurfacePaintRevision& current_revision,
        const SurfacePaintSparseStructuralIdentity& current_identity,
        std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy,
        size_t structural_history_horizon,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    GpuPaintCanonicalStoreShadowStatus publish_terminal_shadow(
        std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
        const SurfacePaintRevision& current_revision,
        const SurfacePaintSparseStructuralIdentity& current_identity,
        std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy,
        size_t structural_history_horizon,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    // Publishes only if the mutation-free retention preflight still names the
    // current owner epoch. Until commit_page_publication(), rollback metadata
    // can discard precisely this candidate and restore the original redo
    // branch without exposing a synthetic Undo step.
    GpuPaintCanonicalStoreShadowStatus publish_terminal_page_transaction(
        std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
        const SurfacePaintRevision& current_revision,
        const GpuPaintPageSemanticIdentityV2& current_identity,
        size_t structural_history_horizon,
        const GpuPaintCanonicalStoreRetentionPreflight& preflight,
        GpuPaintCanonicalStorePublicationToken& transaction,
        GpuPaintCanonicalStoreShadowReport& out_report,
        const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold = {}) noexcept;
    // The retained predecessor may already use cold storage. Only the active
    // publication can read this edge while ordinary history access is blocked.
    std::shared_ptr<const GpuPaintCanonicalStoreValue> publication_predecessor(
        const GpuPaintCanonicalStorePublicationToken& transaction) const noexcept;
    bool commit_page_publication(
        GpuPaintCanonicalStorePublicationToken& transaction) noexcept;
    bool abort_page_publication(
        GpuPaintCanonicalStorePublicationToken& transaction,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;
    GpuPaintCanonicalStoreShadowStatus publish_terminal_shadow(
        std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
        const SurfacePaintRevision& current_revision,
        const GpuPaintPageSemanticIdentityV2& current_identity,
        std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy,
        size_t structural_history_horizon,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    GpuPaintCanonicalStoreShadowStatus reject_terminal_page_authority(
        const SurfacePaintRevision& rejected_revision,
        uint64_t failure_mask,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    // Used by the Page-authority commit gate before it publishes a terminal
    // candidate. The candidate needs no CPU hierarchy/Store projection.
    GpuPaintCanonicalStoreRetentionPreflight preflight_page_publication(
        const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt,
        const SurfacePaintRevision& target_revision,
        const SurfacePaintSparseStructuralIdentity& target_identity,
        const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold = {}) const
        noexcept;
    GpuPaintCanonicalStoreRetentionPreflight preflight_page_publication(
        const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt,
        const SurfacePaintRevision& target_revision,
        const GpuPaintPageSemanticIdentityV2& target_identity,
        const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold = {}) const noexcept;

    std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation> prepare_cold_history(
        GpuPaintCanonicalStoreColdHistoryReport& report,
        std::function<void()> completed = {}) noexcept;
    GpuPaintCanonicalStoreColdHistoryStatus poll_cold_history(
        const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& preparation,
        GpuPaintCanonicalStoreColdHistoryReport& report) const noexcept;
    // Physical-only migration: the existing cursor, redo branch and logical
    // revisions stay unchanged. The caller must rebind the exact display and
    // commit this token, or abort it before returning to the event loop.
    bool adopt_cold_history(
        const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& preparation,
        GpuPaintCanonicalStorePublicationToken& transaction,
        GpuPaintCanonicalStoreColdHistoryReport& report) noexcept;
    void retained_report(GpuPaintCanonicalStoreShadowReport& report) const noexcept;

    GpuPaintCanonicalStoreShadowStatus prepare_history_transition(
        GpuPaintCanonicalStoreHistoryDirection direction,
        const SurfacePaintRevision& target_revision,
        const SurfacePaintSparseStructuralIdentity& target_identity,
        GpuPaintCanonicalStoreHistoryPreflight& out_preflight,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    GpuPaintCanonicalStoreShadowStatus prepare_history_transition(
        GpuPaintCanonicalStoreHistoryDirection direction,
        const SurfacePaintRevision& target_revision,
        const GpuPaintPageSemanticIdentityV2& target_identity,
        GpuPaintCanonicalStoreHistoryPreflight& out_preflight,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    // Page-owner history navigation does not require the legacy CPU Store
    // identity. The immutable target tuple is selected under the same owner
    // lock as the cursor preflight and is returned to rearm GPU residency.
    // Retained implicit-default and StoreProjection origins are legal targets;
    // their original authority eligibility and the redo branch are preserved.
    // No cursor or current-owner mutation occurs until commit.
    GpuPaintCanonicalStoreShadowStatus prepare_page_history_transition(
        GpuPaintCanonicalStoreHistoryDirection direction,
        GpuPaintCanonicalStoreHistoryPreflight& out_preflight,
        GpuPaintCanonicalPageBaseline& out_target_baseline,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    // Resolves an externally retained exact checkpoint in the bounded owner
    // history. A verified physical cold rebind is also accepted. Semantic/hash
    // equality alone never identifies a history position. Preparation neither
    // starts a CPU projection nor changes the current value/cursor; commit
    // applies the existing epoch/source/cursor guard.
    GpuPaintCanonicalStoreShadowStatus prepare_page_history_transition_to_value(
        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& target,
        GpuPaintCanonicalStoreHistoryPreflight& out_preflight,
        GpuPaintCanonicalPageBaseline& out_target_baseline,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    GpuPaintCanonicalStoreShadowStatus commit_history_transition(
        GpuPaintCanonicalStoreHistoryPreflight& preflight,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    GpuPaintCanonicalStoreShadowStatus observe_history_transition(
        GpuPaintCanonicalStoreHistoryDirection direction,
        const SurfacePaintRevision& current_revision,
        const SurfacePaintSparseStructuralIdentity& current_identity,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    GpuPaintCanonicalStoreShadowStatus observe_history_transition(
        GpuPaintCanonicalStoreHistoryDirection direction,
        const SurfacePaintRevision& current_revision,
        const GpuPaintPageSemanticIdentityV2& current_identity,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    // Page-authority publication/history do not start a CPU projection.
    // Poll only observes existing work; explicit compatibility consumers use
    // require_cpu_* to start it and may receive Pending with a zero timeout.
    GpuPaintCanonicalStoreProjectionStatus poll_cpu_projection(
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;
    std::shared_ptr<const SurfacePaintSparseHierarchy> require_cpu_projection(
        uint64_t timeout_ms,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;
    // Page-native compatibility materialization may prepare the complete
    // structural Store on the projection worker. Consumers that need the
    // Store owner (rather than only its hierarchy view) can adopt this exact
    // immutable result without rescanning the model-sized tree on the GUI
    // thread.
    std::shared_ptr<const SurfacePaintSparseStructuralStore>
    require_cpu_store_projection(
        uint64_t timeout_ms,
        GpuPaintCanonicalStoreShadowReport& out_report) noexcept;

    void set_retained_budget(uint64_t budget_bytes) noexcept;
    void reset() noexcept;
    bool initialized() const noexcept;
    bool page_authority_active() const noexcept;
    bool page_authority_circuit_broken() const noexcept;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> current() const noexcept;
    // Read-only O(history horizon) lookup used to bind an already-published
    // legacy origin to its retained Page value. Matches a complete validated
    // Store identity; an implicit-default value has the constant empty Store
    // identity derived without projection. Ambiguous distinct values miss.
    std::shared_ptr<const GpuPaintCanonicalStoreValue>
    retained_page_value_with_compatibility_identity(
        const SurfacePaintSparseStructuralIdentity& identity) const noexcept;
    GpuPaintCanonicalPageBaseline current_page_baseline() const noexcept;
    // Read-only display lookup after a committed cold migration. Requires the
    // exact original receipt and verified physical origin, never just a hash.
    GpuPaintCanonicalPageBaseline rebound_cold_page_baseline(
        const GpuPaintCanonicalPageBaseline& original) const noexcept;
    size_t history_horizon() const noexcept;
    size_t history_size() const noexcept;
    size_t history_cursor() const noexcept;
    // Capture/validate under the owner lock. Failure does not replace out.
    // AllocationFailed is distinct from Stale so consumers may retry pressure.
    GpuPaintCanonicalStoreShadowStatus capture_page_history_snapshot(
        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& expected_current,
        GpuPaintCanonicalPageHistorySnapshot& out) const noexcept;
    bool page_history_snapshot_is_current(
        const GpuPaintCanonicalPageHistorySnapshot& snapshot) const noexcept;

private:
    // Use the publication token's identical entry type so an aborted Page
    // publication can restore the complete redo branch with a noexcept vector
    // swap. The token is a friend-owned implementation detail.
    using HistoryEntry = GpuPaintCanonicalStorePublicationToken::HistoryEntry;
    struct ProjectionTask;

    bool matches_publication_unlocked(const GpuPaintCanonicalStorePublicationToken& transaction) const noexcept;

    static std::shared_ptr<const GpuPaintCanonicalStoreValue> make_value(
        std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
        const SurfacePaintRevision& logical_revision,
        std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy);
    static std::shared_ptr<const GpuPaintCanonicalStoreValue> relabel_value(
        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& source,
        const SurfacePaintRevision& logical_revision);
    static std::shared_ptr<const GpuPaintCanonicalStoreValue> merge_value(
        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& current,
        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& incoming);

    GpuPaintCanonicalStoreShadowStatus publish_terminal_shadow_impl(
        std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
        const SurfacePaintRevision& current_revision,
        const SurfacePaintSparseStructuralIdentity& current_identity,
        std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy,
        size_t structural_history_horizon,
        uint64_t required_owner_epoch,
        uint64_t required_retained_budget_bytes,
        GpuPaintCanonicalStorePublicationToken* transaction,
        GpuPaintCanonicalStoreShadowReport& out_report,
        const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold = {}) noexcept;

    bool cold_history_matches_unlocked(
        const GpuPaintCanonicalStoreColdHistoryPreparation::Task& task) const noexcept;

    void fill_report_unlocked(
        GpuPaintCanonicalStoreShadowReport& report) const noexcept;
    void set_horizon_unlocked(
        size_t structural_history_horizon,
        GpuPaintCanonicalStoreShadowReport& report) noexcept;
    void trim_budget_unlocked(
        GpuPaintCanonicalStoreShadowReport& report) noexcept;
    void replace_value_references_unlocked(
        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& old_value,
        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& new_value)
        noexcept;
    bool start_projection_unlocked(
        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& source)
        noexcept;
    GpuPaintCanonicalStoreProjectionStatus poll_projection_unlocked() noexcept;
    void cancel_projection_unlocked() noexcept;
    void advance_epoch_unlocked() noexcept;

    mutable std::mutex m_mutex;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> m_current;
    std::vector<HistoryEntry> m_history;
    size_t m_history_cursor = 0u;
    size_t m_history_horizon =
        kGpuPaintCanonicalStoreShadowHistoryHorizon;
    uint64_t m_retained_budget_bytes =
        kGpuPaintCanonicalStoreShadowRetainedBudgetBytes;
    uint64_t m_epoch = 1u;
    // Scalar telemetry only. Real publication admission still estimates the
    // immutable owners; no extra Page or CPU Store payload is retained here.
    mutable uint64_t m_retained_accounting_epoch = 0u;
    mutable GpuPaintCanonicalStoreShadowReport m_retained_accounting_cache;
    bool m_page_publication_in_flight = false;
    bool m_page_authority_circuit_broken = false;
    uint64_t m_page_authority_failure_mask = 0u;
    uint64_t m_page_authority_failure_commit_revision = 0u;
    std::shared_ptr<ProjectionTask> m_projection;
    // Weak owner-side lookup for cancellation/reset. The Task's strong slot is
    // held by the detached worker until every frozen Page owner retires.
    std::weak_ptr<GpuPaintCanonicalStoreColdHistoryPreparation::Task>
        m_cold_history_task;
};

} // namespace Slic3r::GUI

#endif // slic3r_GUI_CanonicalStoreValue_hpp_
