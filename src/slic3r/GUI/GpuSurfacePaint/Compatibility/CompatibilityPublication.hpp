#ifndef slic3r_GUI_GpuPaintCompatibilityPublication_hpp_
#define slic3r_GUI_GpuPaintCompatibilityPublication_hpp_

#include "HierarchyCompatibilityBridge.hpp"
#include "../Authority/AuthorityProjectRegistry.hpp"

#include <memory>
#include <optional>
#include <variant>

namespace Slic3r::GUI {

// Synchronous, CPU-only publication. Call on the Registry/compatibility owner's
// thread without yielding or GUI re-entry. The adapter freezes application
// observations immediately before the call; this module never queries a canvas,
// Plater, GL context or worker. All inputs are borrowed for this call only.
struct GpuPaintCompatibilityPublicationDestination {
    GpuPaintAuthorityProjectRegistry& registry;
    GpuPaintHierarchyCompatibilityOwner& compatibility;
    GpuPaintAuthorityModelVolumeKey key;
    const TriangleMesh& mesh;
    FacetsAnnotation& annotation;
};

struct GpuPaintCompatibilityPageProjection {
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    GpuPaintCanonicalPageBaseline baseline;
    const GpuPaintPageStoreProjectionWitness& witness;
};

struct GpuPaintCompatibilityPainterPageProjection {
    GpuPaintCompatibilityPageProjection projection;
    // Exact installed/current Page tuple and renderer residency checks remain
    // in the painter adapter. A failed observation is applied after cloning,
    // at the same stage as the original local publication path.
    bool residency_current;
};

struct GpuPaintCompatibilityProjectPageProjection {
    GpuPaintCompatibilityPageProjection projection;
    size_t source_snapshot_time;
    size_t observed_snapshot_time;
};

struct GpuPaintCompatibilityPainterStoreSource {
    const GpuPaintSparseHierarchyStoreOwner& store;
    std::optional<GpuPaintCompatibilityPainterPageProjection> page;
};

struct GpuPaintCompatibilityProjectStoreSource {
    const GpuPaintSparseHierarchyStoreOwner& store;
    std::optional<GpuPaintCompatibilityProjectPageProjection> page;
};

// PageFinal deliberately has neither a target CPU Store nor a projection
// witness: its sealed candidate and immutable Page baseline are the source.
struct GpuPaintCompatibilityProjectPageFinalSource {
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    GpuPaintCanonicalPageBaseline baseline;
    size_t source_snapshot_time;
    size_t observed_snapshot_time;
};

using GpuPaintCompatibilityPublicationSource = std::variant<
    GpuPaintCompatibilityPainterStoreSource,
    GpuPaintCompatibilityProjectStoreSource,
    GpuPaintCompatibilityProjectPageFinalSource>;

enum class GpuPaintCompatibilityPublicationStatus : uint8_t {
    Rejected = 0,
    Published,
    AlreadyPublished
};

enum class GpuPaintCompatibilityPublicationStage : uint8_t {
    Source = 0,
    RegistryLease,
    AlreadyPublished,
    RegistryMissing,
    RegistryPublicationMismatch,
    CompatibilityReceipt,
    RegistryCopy,
    PageProjectionClaim,
    RegistryClaim,
    RegistryPublication,
    AnnotationPublication,
    Complete
};

const char* gpu_paint_compatibility_publication_stage_name(
    GpuPaintCompatibilityPublicationStage stage) noexcept;

class GpuPaintCompatibilityPublicationAttempt {
public:
    GpuPaintCompatibilityPublicationAttempt() = default;
    GpuPaintCompatibilityPublicationAttempt(
        GpuPaintCompatibilityPublicationAttempt&&) noexcept = default;
    GpuPaintCompatibilityPublicationAttempt& operator=(
        GpuPaintCompatibilityPublicationAttempt&&) = delete;
    GpuPaintCompatibilityPublicationAttempt(
        const GpuPaintCompatibilityPublicationAttempt&) = delete;
    GpuPaintCompatibilityPublicationAttempt& operator=(
        const GpuPaintCompatibilityPublicationAttempt&) = delete;

    GpuPaintCompatibilityPublicationStatus status =
        GpuPaintCompatibilityPublicationStatus::Rejected;
    GpuPaintCompatibilityPublicationStage stage =
        GpuPaintCompatibilityPublicationStage::Source;
    GpuPaintHierarchyCompatibilityStatus compatibility_status =
        GpuPaintHierarchyCompatibilityStatus::StoreUnpublished;
    GpuPaintHierarchyCompatibilityReport compatibility_report;
    GpuPaintAuthorityProjectStatus registry_status =
        GpuPaintAuthorityProjectStatus::InvalidInput;
    GpuPaintAuthorityProjectReport registry_report;
    GpuPaintAuthorityProjectStatus claim_status =
        GpuPaintAuthorityProjectStatus::InvalidInput;
    bool claim_attempted = false;
    bool registry_publication_ready = false;
    uint64_t annotation_token = 0u;

private:
    friend struct GpuPaintCompatibilityPublicationAccess;
    struct ProjectReceiptLifetime {
        GpuPaintAuthorityProjectPublication publication;
        GpuPaintHierarchyCompatibilityHistoryReceipt bridge_receipt;
    };
    // Keep the result alive through the adapter's cache/Scene/GUI tail. After a
    // successful swap workspace owns the *old* live Registry. Member order also
    // preserves the project path's original destruction order: Registry first,
    // then bridge receipt, then publication receipt. Painter receipts stay local
    // and are retired before Bridge publication instead.
    std::optional<ProjectReceiptLifetime> m_project_receipts;
    std::unique_ptr<GpuPaintAuthorityProjectRegistry> m_workspace;
};

// Performs receipt qualification, private Registry preparation, exact annotation
// publication and the final noexcept live-Registry swap. Rejection leaves all
// live values intact. Only the original Registry-copy allocation is caught;
// other exceptions retain the existing Bridge/Registry propagation contract.
// Keep the returned move-only attempt until the adapter function exits.
GpuPaintCompatibilityPublicationAttempt gpu_paint_publish_compatibility(
    GpuPaintCompatibilityPublicationDestination destination,
    const GpuPaintCompatibilityPublicationSource& source,
    GpuPaintHierarchyCompatibilityCandidate& candidate);

} // namespace Slic3r::GUI
#endif
