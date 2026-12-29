#ifndef slic3r_GpuPaintAuthorityCommitDiagnostics_hpp_
#define slic3r_GpuPaintAuthorityCommitDiagnostics_hpp_

#include <cstdint>

namespace Slic3r::GUI {

// Compatibility is a derived value. Once structural authority is privately
// validated and a durable PublicationRequired obligation can be installed, a
// missing compatibility candidate defers only that derived publication; it
// must not turn the whole stroke back into a geometry replay. Missing
// structural proof or a missing obligation remains a real prepublish failure.
struct GpuPaintAuthorityCompatibilityDisposition {
    bool authority_publish_allowed = false;
    bool derived_publication_deferred = false;
};

constexpr GpuPaintAuthorityCompatibilityDisposition
gpu_paint_authority_compatibility_disposition(
    bool authority_enabled,
    bool structural_authority_prevalidated,
    bool publication_obligation_ready,
    bool compatibility_candidate_ready)
{
    if (!authority_enabled)
        return {true, false};
    if (!structural_authority_prevalidated || !publication_obligation_ready)
        return {false, false};
    return {true, !compatibility_candidate_ready};
}

enum class GpuPaintAuthorityCommitStage : uint8_t {
    NotStarted = 0,
    Preconditions,
    LegacyPrepare,
    HierarchyCandidate,
    WorkingJournal,
    JournalCanonicalization,
    JournalQualification,
    StructuralStorePrepare,
    ProjectionPrepare,
    StructuralPrepublish,
    CompatibilityPreflight,
    ProjectPreflight,
    HistoryPreflight,
    DerivedPreflight,
    AtomicCommit,
    Published
};

inline const char* gpu_paint_authority_commit_stage_name(
    GpuPaintAuthorityCommitStage stage)
{
    switch (stage) {
    case GpuPaintAuthorityCommitStage::NotStarted:              return "not_started";
    case GpuPaintAuthorityCommitStage::Preconditions:           return "preconditions";
    case GpuPaintAuthorityCommitStage::LegacyPrepare:           return "legacy_prepare";
    case GpuPaintAuthorityCommitStage::HierarchyCandidate:      return "hierarchy_candidate";
    case GpuPaintAuthorityCommitStage::WorkingJournal:          return "working_journal";
    case GpuPaintAuthorityCommitStage::JournalCanonicalization: return "journal_canonicalization";
    case GpuPaintAuthorityCommitStage::JournalQualification:    return "journal_qualification";
    case GpuPaintAuthorityCommitStage::StructuralStorePrepare:  return "structural_store_prepare";
    case GpuPaintAuthorityCommitStage::ProjectionPrepare:       return "projection_prepare";
    case GpuPaintAuthorityCommitStage::StructuralPrepublish:    return "structural_prepublish";
    case GpuPaintAuthorityCommitStage::CompatibilityPreflight:  return "compatibility_preflight";
    case GpuPaintAuthorityCommitStage::ProjectPreflight:        return "project_preflight";
    case GpuPaintAuthorityCommitStage::HistoryPreflight:        return "history_preflight";
    case GpuPaintAuthorityCommitStage::DerivedPreflight:        return "derived_preflight";
    case GpuPaintAuthorityCommitStage::AtomicCommit:            return "atomic_commit";
    case GpuPaintAuthorityCommitStage::Published:               return "published";
    }
    return "unknown";
}

enum class GpuPaintAuthorityCommitFailureReason : uint8_t {
    None = 0,
    PipelineUnavailable,
    ObservationMismatch,
    LegacyCandidateInvalid,
    LegacyJournalInvalid,
    DomainStateInvalid,
    HierarchyCandidateMissing,
    WorkingJournalMissing,
    WorkBudget,
    FrontierBudget,
    SegmentLimit,
    RootLimit,
    JournalCapacity,
    CowCapacity,
    Timeout,
    JournalCanonicalizationFailed,
    HierarchyIdentityInvalid,
    WorkingQualificationFailed,
    CommitRevisionExhausted,
    StructuralStorePrepareFailed,
    ProjectionPrepareFailed,
    SparseExplicitJournalFailed,
    NoChangeInvariantFailed,
    StructuralRevisionMismatch,
    StructuralDryPublishFailed,
    CompatibilityPrepareFailed,
    CompatibilityObligationFailed,
    ProjectRegistryPrepareFailed,
    HistoryAllocationFailed,
    DerivedAllocationFailed,
    StoreAtomicCommitFailed,
    UnclassifiedPrepublishFailure
};

inline const char* gpu_paint_authority_commit_failure_reason_name(
    GpuPaintAuthorityCommitFailureReason reason)
{
    switch (reason) {
    case GpuPaintAuthorityCommitFailureReason::None:                         return "none";
    case GpuPaintAuthorityCommitFailureReason::PipelineUnavailable:          return "pipeline_unavailable";
    case GpuPaintAuthorityCommitFailureReason::ObservationMismatch:          return "observation_mismatch";
    case GpuPaintAuthorityCommitFailureReason::LegacyCandidateInvalid:       return "legacy_candidate_invalid";
    case GpuPaintAuthorityCommitFailureReason::LegacyJournalInvalid:         return "legacy_journal_invalid";
    case GpuPaintAuthorityCommitFailureReason::DomainStateInvalid:           return "domain_state_invalid";
    case GpuPaintAuthorityCommitFailureReason::HierarchyCandidateMissing:    return "hierarchy_candidate_missing";
    case GpuPaintAuthorityCommitFailureReason::WorkingJournalMissing:        return "working_journal_missing";
    case GpuPaintAuthorityCommitFailureReason::WorkBudget:                  return "work_budget";
    case GpuPaintAuthorityCommitFailureReason::FrontierBudget:              return "frontier_budget";
    case GpuPaintAuthorityCommitFailureReason::SegmentLimit:                return "segment_limit";
    case GpuPaintAuthorityCommitFailureReason::RootLimit:                   return "root_limit";
    case GpuPaintAuthorityCommitFailureReason::JournalCapacity:             return "journal_capacity";
    case GpuPaintAuthorityCommitFailureReason::CowCapacity:                 return "cow_capacity";
    case GpuPaintAuthorityCommitFailureReason::Timeout:                     return "timeout";
    case GpuPaintAuthorityCommitFailureReason::JournalCanonicalizationFailed:return "journal_canonicalization_failed";
    case GpuPaintAuthorityCommitFailureReason::HierarchyIdentityInvalid:     return "hierarchy_identity_invalid";
    case GpuPaintAuthorityCommitFailureReason::WorkingQualificationFailed:   return "working_qualification_failed";
    case GpuPaintAuthorityCommitFailureReason::CommitRevisionExhausted:      return "commit_revision_exhausted";
    case GpuPaintAuthorityCommitFailureReason::StructuralStorePrepareFailed: return "structural_store_prepare_failed";
    case GpuPaintAuthorityCommitFailureReason::ProjectionPrepareFailed:      return "projection_prepare_failed";
    case GpuPaintAuthorityCommitFailureReason::SparseExplicitJournalFailed:  return "sparse_explicit_journal_failed";
    case GpuPaintAuthorityCommitFailureReason::NoChangeInvariantFailed:      return "no_change_invariant_failed";
    case GpuPaintAuthorityCommitFailureReason::StructuralRevisionMismatch:   return "structural_revision_mismatch";
    case GpuPaintAuthorityCommitFailureReason::StructuralDryPublishFailed:   return "structural_dry_publish_failed";
    case GpuPaintAuthorityCommitFailureReason::CompatibilityPrepareFailed:   return "compatibility_prepare_failed";
    case GpuPaintAuthorityCommitFailureReason::CompatibilityObligationFailed:return "compatibility_obligation_failed";
    case GpuPaintAuthorityCommitFailureReason::ProjectRegistryPrepareFailed: return "project_registry_prepare_failed";
    case GpuPaintAuthorityCommitFailureReason::HistoryAllocationFailed:      return "history_allocation_failed";
    case GpuPaintAuthorityCommitFailureReason::DerivedAllocationFailed:      return "derived_allocation_failed";
    case GpuPaintAuthorityCommitFailureReason::StoreAtomicCommitFailed:      return "store_atomic_commit_failed";
    case GpuPaintAuthorityCommitFailureReason::UnclassifiedPrepublishFailure:return "unclassified_prepublish_failure";
    }
    return "unknown";
}

// GPU paint commit outcome diagnostics.
enum class GpuPaintCommitRoute : uint8_t {
    None = 0,
    GpuReadback,
    PageNative,
    CpuReplayFallback,
    Aborted
};

inline const char* gpu_paint_commit_route_name(GpuPaintCommitRoute route)
{
    switch (route) {
    case GpuPaintCommitRoute::GpuReadback:       return "gpu_readback";
    case GpuPaintCommitRoute::PageNative:        return "page_native";
    case GpuPaintCommitRoute::CpuReplayFallback: return "cpu_replay_fallback";
    case GpuPaintCommitRoute::Aborted:           return "aborted";
    case GpuPaintCommitRoute::None:
    default:
        return "none";
    }
}

enum class GpuPaintCommitFallbackReason : uint8_t {
    None = 0,
    ReadbackFailed,
    CommitPreconditionFailed,
    StoreCommitFailed,
    SelectorImportFailed
};

inline const char* gpu_paint_commit_fallback_reason_name(GpuPaintCommitFallbackReason reason)
{
    switch (reason) {
    case GpuPaintCommitFallbackReason::ReadbackFailed: return "readback_failed";
    case GpuPaintCommitFallbackReason::CommitPreconditionFailed: return "commit_precondition_failed";
    case GpuPaintCommitFallbackReason::StoreCommitFailed: return "store_commit_failed";
    case GpuPaintCommitFallbackReason::SelectorImportFailed: return "selector_import_failed";
    case GpuPaintCommitFallbackReason::None:
    default:
        return "none";
    }
}

struct GpuPaintAuthorityCommitResult {
    bool committed = false;
    // True once a streaming Journal Store owns history that no longer
    // exists in GPU buffers. A failed authority preparation must abort that
    // transaction; replaying TriangleSelector would be a second, non-equivalent
    // commit route rather than recovery of the same immutable evidence.
    bool replay_forbidden = false;
    GpuPaintAuthorityCommitStage stage =
        GpuPaintAuthorityCommitStage::NotStarted;
    GpuPaintAuthorityCommitFailureReason reason =
        GpuPaintAuthorityCommitFailureReason::None;

    static GpuPaintAuthorityCommitResult failure(
        GpuPaintAuthorityCommitStage failed_stage,
        GpuPaintAuthorityCommitFailureReason failed_reason,
        bool forbid_replay = false)
    {
        return {false, forbid_replay, failed_stage, failed_reason};
    }

    static GpuPaintAuthorityCommitResult success()
    {
        return {true, true, GpuPaintAuthorityCommitStage::Published,
                GpuPaintAuthorityCommitFailureReason::None};
    }

    explicit operator bool() const { return committed; }
};

} // namespace Slic3r::GUI

#endif // slic3r_GpuPaintAuthorityCommitDiagnostics_hpp_
