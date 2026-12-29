#ifndef slic3r_SurfacePaint_SurfacePaintAuthorityObligationRegistry_hpp_
#define slic3r_SurfacePaint_SurfacePaintAuthorityObligationRegistry_hpp_

// Stable CPU-only registry for P4H authority obligations.
//
// A record belongs to a logical ModelVolume, not to the selected gizmo, Phase1
// resources, a renderer, or a GPU allocation. Once an authority Store is
// claimed, the record remains PublicationRequired until an exactly matching
// compatibility barrier and annotation token are published, or until an
// exactly matching caller explicitly demotes/removes the volume. Save and
// slice enumerate the whole current model and call admit_all(); disappearing
// selection/runtime resources therefore cannot turn an unfinished authority
// publication into an implicit legacy success.
//
// The class is caller-serialized and contains no GL/thread-affine state. Every
// mutation is prepared in a private map and swapped only on success. Physical
// page handles, allocator generations, mesh pointers, and annotation objects
// are intentionally excluded from persistent identity.

#include "SurfacePaintCompatibilityMaterialization.hpp"
#include "SurfacePaintSparseStructuralStore.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <vector>

namespace Slic3r {

inline constexpr uint32_t kSurfacePaintAuthorityObligationRegistryVersion = 1u;
inline constexpr uint64_t kSurfacePaintAuthorityInvalidVolumeId =
    std::numeric_limits<uint64_t>::max();

enum class SurfacePaintAuthorityRoute : uint8_t {
    Legacy = 0,
    PublicationRequired,
    Published
};

enum class SurfacePaintAuthorityObligationStatus : uint8_t {
    Applied = 0,
    NoChange,
    Ready,
    NotApplicable,
    InvalidInput,
    AllocationFailure,
    VolumeNotFound,
    DuplicateVolume,
    MeshMismatch,
    RevisionMismatch,
    StoreIdentityMismatch,
    PublicationRequired,
    BarrierMismatch,
    AnnotationMismatch,
    PendingWork,
    MissingModelVolume
};

const char* surface_paint_authority_obligation_status_name(
    SurfacePaintAuthorityObligationStatus status);

struct SurfacePaintAuthorityClaim {
    uint32_t registry_version = kSurfacePaintAuthorityObligationRegistryVersion;
    uint64_t volume_id = kSurfacePaintAuthorityInvalidVolumeId;
    uint64_t mesh_hash = 0u;
    SurfacePaintRevision store_revision;
    SurfacePaintSparseStructuralIdentity store_identity;
};

struct SurfacePaintAuthorityPublication {
    SurfacePaintAuthorityClaim claim;
    SurfacePaintCompatibilityBarrierToken barrier;
    // Stable digest/token of the FacetsAnnotation value actually published by
    // the GUI adapter. Save/slice observations must present the same token.
    uint64_t annotation_token = 0u;
};

struct SurfacePaintAuthorityObligationRecord {
    uint32_t registry_version = kSurfacePaintAuthorityObligationRegistryVersion;
    SurfacePaintAuthorityRoute route = SurfacePaintAuthorityRoute::Legacy;
    uint64_t volume_id = kSurfacePaintAuthorityInvalidVolumeId;
    uint64_t mesh_hash = 0u;
    SurfacePaintRevision store_revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    SurfacePaintCompatibilityBarrierToken barrier;
    uint64_t annotation_token = 0u;
    uint64_t publication_serial = 0u;

    bool operator==(const SurfacePaintAuthorityObligationRecord& other) const;
    bool operator!=(const SurfacePaintAuthorityObligationRecord& other) const
    {
        return !(*this == other);
    }
};

// One current full-model observation. Published authority records require all
// fields to match. Legacy/unregistered records ignore Store and annotation
// fields, but pending work is always rejected at the common flush boundary.
struct SurfacePaintAuthorityObservation {
    uint64_t volume_id = kSurfacePaintAuthorityInvalidVolumeId;
    uint64_t mesh_hash = 0u;
    SurfacePaintRevision store_revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    uint64_t annotation_token = 0u;
    bool has_pending_work = true;
};

struct SurfacePaintAuthorityAdmissionToken {
    uint64_t volume_id = kSurfacePaintAuthorityInvalidVolumeId;
    uint64_t mesh_hash = 0u;
    SurfacePaintRevision store_revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    SurfacePaintCompatibilityBarrierToken barrier;
    uint64_t annotation_token = 0u;
    uint64_t publication_serial = 0u;

    bool operator==(const SurfacePaintAuthorityAdmissionToken& other) const;
    bool operator!=(const SurfacePaintAuthorityAdmissionToken& other) const
    {
        return !(*this == other);
    }
};

struct SurfacePaintAuthorityAdmissionReport {
    SurfacePaintAuthorityObligationStatus status =
        SurfacePaintAuthorityObligationStatus::InvalidInput;
    uint64_t first_failed_volume_id = kSurfacePaintAuthorityInvalidVolumeId;
    uint64_t observed_volume_count = 0u;
    uint64_t authority_volume_count = 0u;
};

class SurfacePaintAuthorityObligationRegistry {
public:
    SurfacePaintAuthorityObligationRegistry() = default;
    SurfacePaintAuthorityObligationRegistry(
        const SurfacePaintAuthorityObligationRegistry&) = default;
    SurfacePaintAuthorityObligationRegistry(
        SurfacePaintAuthorityObligationRegistry&&) noexcept = default;

    // Copy assignment intentionally uses copy-then-swap. Allocating the
    // private parameter may throw, but the destination is untouched until the
    // complete map and publication serial exist. swap() is the no-allocation
    // publication primitive used by higher-level History preflight.
    SurfacePaintAuthorityObligationRegistry& operator=(
        SurfacePaintAuthorityObligationRegistry other);
    void swap(SurfacePaintAuthorityObligationRegistry& other) noexcept;

    SurfacePaintAuthorityObligationStatus claim(
        const SurfacePaintAuthorityClaim& claim);
    SurfacePaintAuthorityObligationStatus publish(
        const SurfacePaintAuthorityPublication& publication);

    // Releases an exactly Published record when its short-lived structural
    // runtime owner has disappeared, allowing the unchanged, already
    // materialized Model annotation to become the Legacy reseed source for a
    // later Authority runtime. This is deliberately stricter than ordinary
    // demotion: revision, Store identity, compatibility barrier, and the
    // current annotation token must all match the durable Published record.
    // PublicationRequired can never be released because its structural value
    // has not reached Model annotation. Failure leaves the registry unchanged.
    SurfacePaintAuthorityObligationStatus release_published_for_reseed(
        const SurfacePaintAuthorityPublication& expected_published);
    SurfacePaintAuthorityObligationStatus demote_legacy(
        const SurfacePaintAuthorityClaim& expected_current);
    // Identity-checked, allocation-free removal. Rejection leaves every record unchanged.
    SurfacePaintAuthorityObligationStatus remove_volume(
        uint64_t volume_id, uint64_t expected_mesh_hash);

    // Failure leaves out_record unchanged.
    SurfacePaintAuthorityObligationStatus query(
        uint64_t volume_id,
        SurfacePaintAuthorityObligationRecord& out_record) const;

    // Allocation-free admission for one volume at an interactive edit/render
    // boundary. Unlike admit_all(), this does not require observations for
    // every authority volume in the project. It still requires this record to
    // be Published and checks the complete Store, annotation, pending-work,
    // and compatibility-barrier identity before returning its token. Failure
    // leaves out_token unchanged.
    SurfacePaintAuthorityObligationStatus admit_volume(
        const SurfacePaintAuthorityObservation& observation,
        SurfacePaintAuthorityAdmissionToken& out_token) const;

    // Failure leaves out_tokens unchanged. Successful tokens contain only
    // Published authority volumes and are sorted by volume_id; legacy volumes
    // need no compatibility token. Every Required/Published registry record
    // must occur in the supplied full-model observations.
    SurfacePaintAuthorityObligationStatus admit_all(
        const std::vector<SurfacePaintAuthorityObservation>& observations,
        std::vector<SurfacePaintAuthorityAdmissionToken>& out_tokens,
        SurfacePaintAuthorityAdmissionReport& out_report) const;

    size_t size() const { return m_records.size(); }

private:
    using Records = std::map<uint64_t, SurfacePaintAuthorityObligationRecord>;
    Records m_records;
    uint64_t m_publication_serial = 0u;
};

inline void swap(SurfacePaintAuthorityObligationRegistry& lhs,
                 SurfacePaintAuthorityObligationRegistry& rhs) noexcept
{
    lhs.swap(rhs);
}

} // namespace Slic3r

#endif // slic3r_SurfacePaint_SurfacePaintAuthorityObligationRegistry_hpp_
