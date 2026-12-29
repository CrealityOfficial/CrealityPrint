#include "SurfacePaintAuthorityObligationRegistry.hpp"

#include <algorithm>
#include <new>
#include <set>
#include <utility>

namespace Slic3r {
namespace {

template<class Integer> void fnv1a_append_integer(uint64_t& hash, Integer value)
{
    constexpr uint64_t kFnvPrime = 1099511628211ULL;
    for (size_t byte = 0u; byte < sizeof(Integer); ++byte) {
        hash ^= static_cast<uint8_t>((value >> (byte * 8u)) &
                                     static_cast<Integer>(0xffu));
        hash *= kFnvPrime;
    }
}

bool valid_identity(const SurfacePaintSparseStructuralIdentity& identity)
{
    return identity.identity_version ==
               kSurfacePaintSparseStructuralHashVersion &&
           identity.visible_hash != 0u && identity.structure_hash != 0u;
}

bool valid_claim(const SurfacePaintAuthorityClaim& claim)
{
    return claim.registry_version ==
               kSurfacePaintAuthorityObligationRegistryVersion &&
           claim.volume_id != kSurfacePaintAuthorityInvalidVolumeId &&
           claim.mesh_hash != 0u && valid_identity(claim.store_identity);
}

bool revision_advances(const SurfacePaintRevision& before,
                       const SurfacePaintRevision& after)
{
    return after.mesh_revision == before.mesh_revision &&
           after.domain_revision == before.domain_revision &&
           after.commit_revision > before.commit_revision;
}

bool valid_barrier(const SurfacePaintAuthorityPublication& publication)
{
    const SurfacePaintAuthorityClaim& claim = publication.claim;
    const SurfacePaintCompatibilityBarrierToken& token = publication.barrier;
    const bool exact_import = token.barrier_version == kSurfacePaintExactImportBarrierVersion;
    if ((token.barrier_version != kSurfacePaintCompatibilityBarrierVersion && !exact_import) ||
        token.volume_id != claim.volume_id ||
        token.mesh_revision != claim.store_revision.mesh_revision ||
        token.domain_revision != claim.store_revision.domain_revision ||
        token.commit_revision != claim.store_revision.commit_revision ||
        token.store_logical_hash != claim.store_identity.visible_hash ||
        token.hierarchy_hash != claim.store_identity.visible_hash ||
        token.materialization_plan_hash == 0u || token.facet_count == 0u ||
        publication.annotation_token == 0u)
        return false;

    if (exact_import && token.materialization_plan_hash != publication.annotation_token)
        return false;

    uint64_t hash = 14695981039346656037ULL;
    fnv1a_append_integer(hash, token.barrier_version);
    fnv1a_append_integer(hash, token.volume_id);
    fnv1a_append_integer(hash, token.mesh_revision);
    fnv1a_append_integer(hash, token.domain_revision);
    fnv1a_append_integer(hash, token.commit_revision);
    fnv1a_append_integer(hash, token.store_logical_hash);
    fnv1a_append_integer(hash, token.hierarchy_hash);
    fnv1a_append_integer(hash, token.materialization_plan_hash);
    fnv1a_append_integer(hash, token.facet_count);
    fnv1a_append_integer(hash, token.selector_bit_count);
    return token.input_hash == hash;
}

} // namespace

const char* surface_paint_authority_obligation_status_name(
    SurfacePaintAuthorityObligationStatus status)
{
    switch (status) {
    case SurfacePaintAuthorityObligationStatus::Applied: return "applied";
    case SurfacePaintAuthorityObligationStatus::NoChange: return "no_change";
    case SurfacePaintAuthorityObligationStatus::Ready: return "ready";
    case SurfacePaintAuthorityObligationStatus::NotApplicable: return "not_applicable";
    case SurfacePaintAuthorityObligationStatus::InvalidInput: return "invalid_input";
    case SurfacePaintAuthorityObligationStatus::AllocationFailure: return "allocation_failure";
    case SurfacePaintAuthorityObligationStatus::VolumeNotFound: return "volume_not_found";
    case SurfacePaintAuthorityObligationStatus::DuplicateVolume: return "duplicate_volume";
    case SurfacePaintAuthorityObligationStatus::MeshMismatch: return "mesh_mismatch";
    case SurfacePaintAuthorityObligationStatus::RevisionMismatch: return "revision_mismatch";
    case SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch: return "store_identity_mismatch";
    case SurfacePaintAuthorityObligationStatus::PublicationRequired: return "publication_required";
    case SurfacePaintAuthorityObligationStatus::BarrierMismatch: return "barrier_mismatch";
    case SurfacePaintAuthorityObligationStatus::AnnotationMismatch: return "annotation_mismatch";
    case SurfacePaintAuthorityObligationStatus::PendingWork: return "pending_work";
    case SurfacePaintAuthorityObligationStatus::MissingModelVolume: return "missing_model_volume";
    }
    return "unknown";
}

bool SurfacePaintAuthorityObligationRecord::operator==(
    const SurfacePaintAuthorityObligationRecord& other) const
{
    return registry_version == other.registry_version &&
           route == other.route && volume_id == other.volume_id &&
           mesh_hash == other.mesh_hash &&
           store_revision == other.store_revision &&
           store_identity == other.store_identity &&
           barrier == other.barrier &&
           annotation_token == other.annotation_token &&
           publication_serial == other.publication_serial;
}

bool SurfacePaintAuthorityAdmissionToken::operator==(
    const SurfacePaintAuthorityAdmissionToken& other) const
{
    return volume_id == other.volume_id && mesh_hash == other.mesh_hash &&
           store_revision == other.store_revision &&
           store_identity == other.store_identity &&
           barrier == other.barrier &&
           annotation_token == other.annotation_token &&
           publication_serial == other.publication_serial;
}

SurfacePaintAuthorityObligationRegistry&
SurfacePaintAuthorityObligationRegistry::operator=(
    SurfacePaintAuthorityObligationRegistry other)
{
    swap(other);
    return *this;
}

void SurfacePaintAuthorityObligationRegistry::swap(
    SurfacePaintAuthorityObligationRegistry& other) noexcept
{
    m_records.swap(other.m_records);
    using std::swap;
    swap(m_publication_serial, other.m_publication_serial);
}

SurfacePaintAuthorityObligationStatus
SurfacePaintAuthorityObligationRegistry::claim(
    const SurfacePaintAuthorityClaim& claim_value)
{
    if (!valid_claim(claim_value))
        return SurfacePaintAuthorityObligationStatus::InvalidInput;
    const auto found = m_records.find(claim_value.volume_id);
    if (found != m_records.end()) {
        const SurfacePaintAuthorityObligationRecord& current = found->second;
        if (current.mesh_hash != claim_value.mesh_hash)
            return SurfacePaintAuthorityObligationStatus::MeshMismatch;
        if (current.store_revision == claim_value.store_revision) {
            if (current.store_identity != claim_value.store_identity)
                return SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
            if (current.route != SurfacePaintAuthorityRoute::Legacy)
                return SurfacePaintAuthorityObligationStatus::NoChange;
        }
        else if (!revision_advances(current.store_revision,
                               claim_value.store_revision))
            return SurfacePaintAuthorityObligationStatus::RevisionMismatch;
    }

    try {
        Records candidate = m_records;
        SurfacePaintAuthorityObligationRecord record;
        record.route = SurfacePaintAuthorityRoute::PublicationRequired;
        record.volume_id = claim_value.volume_id;
        record.mesh_hash = claim_value.mesh_hash;
        record.store_revision = claim_value.store_revision;
        record.store_identity = claim_value.store_identity;
        candidate[claim_value.volume_id] = record;
        m_records.swap(candidate);
        return SurfacePaintAuthorityObligationStatus::Applied;
    } catch (const std::bad_alloc&) {
        return SurfacePaintAuthorityObligationStatus::AllocationFailure;
    }
}

SurfacePaintAuthorityObligationStatus
SurfacePaintAuthorityObligationRegistry::publish(
    const SurfacePaintAuthorityPublication& publication)
{
    if (!valid_claim(publication.claim))
        return SurfacePaintAuthorityObligationStatus::InvalidInput;
    const auto found = m_records.find(publication.claim.volume_id);
    if (found == m_records.end())
        return SurfacePaintAuthorityObligationStatus::VolumeNotFound;
    const SurfacePaintAuthorityObligationRecord& current = found->second;
    if (current.mesh_hash != publication.claim.mesh_hash)
        return SurfacePaintAuthorityObligationStatus::MeshMismatch;
    if (current.store_revision != publication.claim.store_revision)
        return SurfacePaintAuthorityObligationStatus::RevisionMismatch;
    if (current.store_identity != publication.claim.store_identity)
        return SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
    if (!valid_barrier(publication))
        return SurfacePaintAuthorityObligationStatus::BarrierMismatch;
    if (current.route == SurfacePaintAuthorityRoute::Published) {
        return current.barrier == publication.barrier &&
                       current.annotation_token == publication.annotation_token ?
            SurfacePaintAuthorityObligationStatus::NoChange :
            SurfacePaintAuthorityObligationStatus::BarrierMismatch;
    }
    if (current.route != SurfacePaintAuthorityRoute::PublicationRequired)
        return SurfacePaintAuthorityObligationStatus::PublicationRequired;
    if (m_publication_serial == std::numeric_limits<uint64_t>::max())
        return SurfacePaintAuthorityObligationStatus::InvalidInput;

    try {
        Records candidate = m_records;
        SurfacePaintAuthorityObligationRecord& record =
            candidate.find(publication.claim.volume_id)->second;
        record.route = SurfacePaintAuthorityRoute::Published;
        record.barrier = publication.barrier;
        record.annotation_token = publication.annotation_token;
        record.publication_serial = m_publication_serial + 1u;
        m_records.swap(candidate);
        ++m_publication_serial;
        return SurfacePaintAuthorityObligationStatus::Applied;
    } catch (const std::bad_alloc&) {
        return SurfacePaintAuthorityObligationStatus::AllocationFailure;
    }
}

SurfacePaintAuthorityObligationStatus
SurfacePaintAuthorityObligationRegistry::demote_legacy(
    const SurfacePaintAuthorityClaim& expected_current)
{
    if (!valid_claim(expected_current))
        return SurfacePaintAuthorityObligationStatus::InvalidInput;
    const auto found = m_records.find(expected_current.volume_id);
    if (found == m_records.end())
        return SurfacePaintAuthorityObligationStatus::VolumeNotFound;
    if (found->second.mesh_hash != expected_current.mesh_hash)
        return SurfacePaintAuthorityObligationStatus::MeshMismatch;
    if (found->second.store_revision != expected_current.store_revision)
        return SurfacePaintAuthorityObligationStatus::RevisionMismatch;
    if (found->second.store_identity != expected_current.store_identity)
        return SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
    if (found->second.route == SurfacePaintAuthorityRoute::Legacy)
        return SurfacePaintAuthorityObligationStatus::NoChange;
    try {
        Records candidate = m_records;
        SurfacePaintAuthorityObligationRecord& record =
            candidate.find(expected_current.volume_id)->second;
        record.route = SurfacePaintAuthorityRoute::Legacy;
        record.barrier = {};
        record.annotation_token = 0u;
        record.publication_serial = 0u;
        m_records.swap(candidate);
        return SurfacePaintAuthorityObligationStatus::Applied;
    } catch (const std::bad_alloc&) {
        return SurfacePaintAuthorityObligationStatus::AllocationFailure;
    }
}

SurfacePaintAuthorityObligationStatus
SurfacePaintAuthorityObligationRegistry::release_published_for_reseed(
    const SurfacePaintAuthorityPublication& expected_published)
{
    if (!valid_claim(expected_published.claim))
        return SurfacePaintAuthorityObligationStatus::InvalidInput;
    const auto found = m_records.find(expected_published.claim.volume_id);
    if (found == m_records.end())
        return SurfacePaintAuthorityObligationStatus::VolumeNotFound;

    const SurfacePaintAuthorityObligationRecord& current = found->second;
    if (current.mesh_hash != expected_published.claim.mesh_hash)
        return SurfacePaintAuthorityObligationStatus::MeshMismatch;
    if (current.store_revision != expected_published.claim.store_revision)
        return SurfacePaintAuthorityObligationStatus::RevisionMismatch;
    if (current.store_identity != expected_published.claim.store_identity)
        return SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
    if (current.route == SurfacePaintAuthorityRoute::PublicationRequired)
        return SurfacePaintAuthorityObligationStatus::PublicationRequired;
    if (current.route != SurfacePaintAuthorityRoute::Published)
        return SurfacePaintAuthorityObligationStatus::NotApplicable;
    if (!valid_barrier(expected_published) ||
        current.barrier != expected_published.barrier)
        return SurfacePaintAuthorityObligationStatus::BarrierMismatch;
    if (current.annotation_token != expected_published.annotation_token)
        return SurfacePaintAuthorityObligationStatus::AnnotationMismatch;

    try {
        Records candidate = m_records;
        candidate.erase(expected_published.claim.volume_id);
        m_records.swap(candidate);
        return SurfacePaintAuthorityObligationStatus::Applied;
    } catch (const std::bad_alloc&) {
        return SurfacePaintAuthorityObligationStatus::AllocationFailure;
    }
}

SurfacePaintAuthorityObligationStatus
SurfacePaintAuthorityObligationRegistry::remove_volume(
    uint64_t volume_id, uint64_t expected_mesh_hash)
{
    if (volume_id == kSurfacePaintAuthorityInvalidVolumeId ||
        expected_mesh_hash == 0u)
        return SurfacePaintAuthorityObligationStatus::InvalidInput;
    const auto found = m_records.find(volume_id);
    if (found == m_records.end())
        return SurfacePaintAuthorityObligationStatus::VolumeNotFound;
    if (found->second.mesh_hash != expected_mesh_hash)
        return SurfacePaintAuthorityObligationStatus::MeshMismatch;
    // All validation is complete. Iterator erase cannot allocate, so retirement
    // after an admitted annotation remap cannot leave a stale owner on OOM.
    m_records.erase(found);
    return SurfacePaintAuthorityObligationStatus::Applied;
}

SurfacePaintAuthorityObligationStatus
SurfacePaintAuthorityObligationRegistry::query(
    uint64_t volume_id,
    SurfacePaintAuthorityObligationRecord& out_record) const
{
    if (volume_id == kSurfacePaintAuthorityInvalidVolumeId)
        return SurfacePaintAuthorityObligationStatus::InvalidInput;
    const auto found = m_records.find(volume_id);
    if (found == m_records.end())
        return SurfacePaintAuthorityObligationStatus::VolumeNotFound;
    out_record = found->second;
    return SurfacePaintAuthorityObligationStatus::Ready;
}

SurfacePaintAuthorityObligationStatus
SurfacePaintAuthorityObligationRegistry::admit_volume(
    const SurfacePaintAuthorityObservation& observation,
    SurfacePaintAuthorityAdmissionToken& out_token) const
{
    if (observation.volume_id == kSurfacePaintAuthorityInvalidVolumeId ||
        observation.mesh_hash == 0u)
        return SurfacePaintAuthorityObligationStatus::InvalidInput;
    if (observation.has_pending_work)
        return SurfacePaintAuthorityObligationStatus::PendingWork;
    const auto found = m_records.find(observation.volume_id);
    if (found == m_records.end())
        return SurfacePaintAuthorityObligationStatus::NotApplicable;
    const SurfacePaintAuthorityObligationRecord& record = found->second;
    if (record.mesh_hash != observation.mesh_hash)
        return SurfacePaintAuthorityObligationStatus::MeshMismatch;
    if (record.route == SurfacePaintAuthorityRoute::Legacy)
        return SurfacePaintAuthorityObligationStatus::NotApplicable;
    if (record.route != SurfacePaintAuthorityRoute::Published)
        return SurfacePaintAuthorityObligationStatus::PublicationRequired;
    if (record.store_revision != observation.store_revision)
        return SurfacePaintAuthorityObligationStatus::RevisionMismatch;
    if (record.store_identity != observation.store_identity)
        return SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
    if (record.annotation_token != observation.annotation_token)
        return SurfacePaintAuthorityObligationStatus::AnnotationMismatch;

    SurfacePaintAuthorityAdmissionToken candidate{
        record.volume_id, record.mesh_hash, record.store_revision,
        record.store_identity, record.barrier, record.annotation_token,
        record.publication_serial};
    out_token = candidate;
    return SurfacePaintAuthorityObligationStatus::Ready;
}

SurfacePaintAuthorityObligationStatus
SurfacePaintAuthorityObligationRegistry::admit_all(
    const std::vector<SurfacePaintAuthorityObservation>& observations,
    std::vector<SurfacePaintAuthorityAdmissionToken>& out_tokens,
    SurfacePaintAuthorityAdmissionReport& out_report) const
{
    SurfacePaintAuthorityAdmissionReport report;
    report.observed_volume_count = observations.size();
    std::vector<SurfacePaintAuthorityAdmissionToken> candidate;
    std::set<uint64_t> seen;
    try {
        candidate.reserve(m_records.size());
        for (const SurfacePaintAuthorityObservation& observation : observations) {
            if (observation.volume_id == kSurfacePaintAuthorityInvalidVolumeId ||
                observation.mesh_hash == 0u) {
                report.status = SurfacePaintAuthorityObligationStatus::InvalidInput;
                report.first_failed_volume_id = observation.volume_id;
                out_report = report;
                return report.status;
            }
            if (!seen.insert(observation.volume_id).second) {
                report.status = SurfacePaintAuthorityObligationStatus::DuplicateVolume;
                report.first_failed_volume_id = observation.volume_id;
                out_report = report;
                return report.status;
            }
            if (observation.has_pending_work) {
                report.status = SurfacePaintAuthorityObligationStatus::PendingWork;
                report.first_failed_volume_id = observation.volume_id;
                out_report = report;
                return report.status;
            }
            const auto found = m_records.find(observation.volume_id);
            if (found == m_records.end())
                continue;
            const SurfacePaintAuthorityObligationRecord& record = found->second;
            if (record.mesh_hash != observation.mesh_hash) {
                report.status = SurfacePaintAuthorityObligationStatus::MeshMismatch;
                report.first_failed_volume_id = observation.volume_id;
                out_report = report;
                return report.status;
            }
            if (record.route == SurfacePaintAuthorityRoute::Legacy)
                continue;
            ++report.authority_volume_count;
            if (record.route == SurfacePaintAuthorityRoute::PublicationRequired) {
                report.status = SurfacePaintAuthorityObligationStatus::PublicationRequired;
                report.first_failed_volume_id = observation.volume_id;
                out_report = report;
                return report.status;
            }
            if (record.store_revision != observation.store_revision) {
                report.status = SurfacePaintAuthorityObligationStatus::RevisionMismatch;
                report.first_failed_volume_id = observation.volume_id;
                out_report = report;
                return report.status;
            }
            if (record.store_identity != observation.store_identity) {
                report.status = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
                report.first_failed_volume_id = observation.volume_id;
                out_report = report;
                return report.status;
            }
            if (record.annotation_token != observation.annotation_token) {
                report.status = SurfacePaintAuthorityObligationStatus::AnnotationMismatch;
                report.first_failed_volume_id = observation.volume_id;
                out_report = report;
                return report.status;
            }
            candidate.push_back({record.volume_id, record.mesh_hash,
                                 record.store_revision, record.store_identity,
                                 record.barrier, record.annotation_token,
                                 record.publication_serial});
        }
        for (const auto& entry : m_records) {
            if (entry.second.route != SurfacePaintAuthorityRoute::Legacy &&
                seen.count(entry.first) == 0u) {
                report.status = SurfacePaintAuthorityObligationStatus::MissingModelVolume;
                report.first_failed_volume_id = entry.first;
                out_report = report;
                return report.status;
            }
        }
        std::sort(candidate.begin(), candidate.end(),
            [](const SurfacePaintAuthorityAdmissionToken& lhs,
               const SurfacePaintAuthorityAdmissionToken& rhs) {
                return lhs.volume_id < rhs.volume_id;
            });
    } catch (const std::bad_alloc&) {
        report.status = SurfacePaintAuthorityObligationStatus::AllocationFailure;
        out_report = report;
        return report.status;
    }

    report.status = candidate.empty() ?
        SurfacePaintAuthorityObligationStatus::NotApplicable :
        SurfacePaintAuthorityObligationStatus::Ready;
    out_tokens = std::move(candidate);
    out_report = report;
    return report.status;
}

} // namespace Slic3r
