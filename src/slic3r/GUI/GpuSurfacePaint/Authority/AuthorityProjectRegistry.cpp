#include "AuthorityProjectRegistry.hpp"
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
#include "tests/gpu_surface_paint/page_hover/HistoryRecovery.hpp"
#endif
#include "../Archive/CanonicalPageSource.hpp"
#include "../Compatibility/HierarchyCompatibilityBridge.hpp"
#include "../Integration/ApplicationHistoryRetention.hpp"

#include <algorithm>
#include <new>
#include <set>
#include <type_traits>
#include <utility>

namespace Slic3r {
namespace GUI {
namespace {

constexpr uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;

template<class Integer>
void append_identity_integer(uint64_t& hash, Integer value)
{
    static_assert(std::is_integral<Integer>::value,
                  "Authority identity fields must be integers");
    using Unsigned = typename std::make_unsigned<Integer>::type;
    Unsigned encoded = static_cast<Unsigned>(value);
    for (size_t byte = 0u; byte < sizeof(Unsigned); ++byte) {
        hash ^= static_cast<uint8_t>(encoded & Unsigned{0xffu});
        hash *= kFnvPrime;
        encoded >>= 8u;
    }
}

bool key_matches_claim(const GpuPaintAuthorityModelVolumeKey& key,
                       const SurfacePaintAuthorityClaim& claim)
{
    return key.volume_id == claim.volume_id &&
           key.mesh_hash == claim.mesh_hash;
}

template<class Left, class Right>
bool same_weak_owner(const Left& left, const Right& right) noexcept
{
    return !left.owner_before(right) && !right.owner_before(left);
}

bool retained_origin_kind(const GpuPaintCanonicalStoreValue& value,
    const GpuPaintCanonicalPageBaseline& baseline) noexcept
{
    return value.valid() && value.page_backed() && baseline.valid() &&
        ((value.kind() == GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage && !baseline.receipt) ||
         (value.kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
          baseline.cpu_store_fallback_available && baseline.compatibility_identity_available));
}

std::shared_ptr<const GpuPaintPageSemanticChunkTree> baseline_semantic_tree(
    const GpuPaintCanonicalPageBaseline& baseline) noexcept
{
    return baseline.receipt ? baseline.receipt->page_semantic_tree() :
        (baseline.archive ? baseline.archive->page_semantic_tree : nullptr);
}

bool same_page_baseline(const GpuPaintCanonicalPageBaseline& left,
    const GpuPaintCanonicalPageBaseline& right) noexcept
{
    return left.valid() && right.valid() && left.version == right.version &&
        left.revision == right.revision && left.semantic_identity == right.semantic_identity &&
        left.compatibility_identity_available == right.compatibility_identity_available &&
        (!left.compatibility_identity_available || left.compatibility_identity == right.compatibility_identity) &&
        left.receipt == right.receipt && left.archive == right.archive &&
        left.canonical_source == right.canonical_source && left.root_count == right.root_count &&
        left.default_state == right.default_state && left.page_authority == right.page_authority;
}

} // namespace

bool gpu_paint_authority_annotation_token(
    const TriangleSelector::TriangleSplittingData& data,
    uint64_t& out_token)
{
    int previous_triangle = -1;
    int previous_start = -1;
    for (const TriangleSelector::TriangleBitStreamMapping& mapping :
         data.triangles_to_split) {
        if (mapping.triangle_idx < 0 || mapping.bitstream_start_idx < 0 ||
            mapping.triangle_idx <= previous_triangle ||
            mapping.bitstream_start_idx < previous_start ||
            static_cast<size_t>(mapping.bitstream_start_idx) >
                data.bitstream.size())
            return false;
        previous_triangle = mapping.triangle_idx;
        previous_start = mapping.bitstream_start_idx;
    }

    uint64_t hash = kFnvOffset;
    append_identity_integer(
        hash, kGpuPaintAuthorityAnnotationTokenVersion);
    append_identity_integer(
        hash, static_cast<uint64_t>(data.triangles_to_split.size()));
    for (const TriangleSelector::TriangleBitStreamMapping& mapping :
         data.triangles_to_split) {
        append_identity_integer(
            hash, static_cast<uint32_t>(mapping.triangle_idx));
        append_identity_integer(
            hash, static_cast<uint32_t>(mapping.bitstream_start_idx));
    }
    append_identity_integer(
        hash, static_cast<uint64_t>(data.bitstream.size()));
    for (bool bit : data.bitstream)
        append_identity_integer(hash, static_cast<uint8_t>(bit));
    append_identity_integer(
        hash, static_cast<uint64_t>(data.used_states.size()));
    for (bool used : data.used_states)
        append_identity_integer(hash, static_cast<uint8_t>(used));
    out_token = hash;
    return true;
}

GpuPaintAuthorityProjectRegistry::GpuPaintAuthorityProjectRegistry(GpuPaintAnnotationTarget target)
    : m_annotation_target(target), m_owner_thread(std::this_thread::get_id())
{}

GpuPaintAuthorityProjectRegistry&
GpuPaintAuthorityProjectRegistry::operator=(
    GpuPaintAuthorityProjectRegistry other)
{
    swap(other);
    return *this;
}

void GpuPaintAuthorityProjectRegistry::swap(
    GpuPaintAuthorityProjectRegistry& other) noexcept
{
    using std::swap;
    swap(m_annotation_target, other.m_annotation_target);
    swap(m_owner_thread, other.m_owner_thread);
    swap(m_project_identity, other.m_project_identity);
    m_registry.swap(other.m_registry);
    m_volume_owners.swap(other.m_volume_owners);
    m_legacy_conversions.swap(other.m_legacy_conversions);
}

bool GpuPaintAuthorityProjectRegistry::on_owner_thread() const
{
    return std::this_thread::get_id() == m_owner_thread;
}

std::vector<uint64_t> GpuPaintAuthorityProjectRegistry::authority_volume_ids() const
{
    std::vector<uint64_t> ids;
    ids.reserve(m_volume_owners.size());
    for (const auto& item : m_volume_owners)
        ids.emplace_back(item.first);
    return ids;
}

bool GpuPaintAuthorityProjectRegistry::valid_key(
    const GpuPaintAuthorityModelVolumeKey& key) const
{
    return key.bridge_version == kGpuPaintAuthorityProjectRegistryVersion &&
           surface_paint_annotation_target_valid(key.annotation_target) &&
           key.annotation_target == m_annotation_target &&
           key.project_identity != kGpuPaintAuthorityInvalidProjectIdentity &&
           key.object_id != kGpuPaintAuthorityInvalidObjectId &&
           key.volume_id != kSurfacePaintAuthorityInvalidVolumeId &&
           key.mesh_hash != 0u;
}

bool gpu_paint_exact_import_origin_receipt_valid(
    const GpuPaintAuthorityModelVolumeKey& key, uint32_t expected_facet_count,
    const GpuPaintAuthorityCompatibilityReceipt& receipt) noexcept
{
    const auto& barrier = receipt.barrier;
    if (receipt.proof_kind != GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin ||
        receipt.receipt_version != kGpuPaintAuthorityCompatibilityReceiptVersion ||
        !expected_facet_count || !key.mesh_hash || !receipt.annotation_token ||
        receipt.store_identity.identity_version != kSurfacePaintSparseStructuralHashVersion ||
        !receipt.store_identity.visible_hash || receipt.topology || receipt.canonical_topology ||
        receipt.source_topology_hash || receipt.composed_projection ||
        barrier.barrier_version != kSurfacePaintExactImportBarrierVersion ||
        barrier.volume_id != key.volume_id || barrier.facet_count != expected_facet_count ||
        barrier.mesh_revision != receipt.source_revision.mesh_revision ||
        barrier.domain_revision != receipt.source_revision.domain_revision ||
        barrier.commit_revision != receipt.source_revision.commit_revision ||
        barrier.store_logical_hash != receipt.store_identity.visible_hash ||
        barrier.hierarchy_hash != receipt.store_identity.visible_hash ||
        barrier.materialization_plan_hash != receipt.annotation_token || !barrier.input_hash)
        return false;
    SurfacePaintCompatibilityBarrierRequest request;
    request.volume_id = key.volume_id;
    request.mesh_revision = receipt.source_revision.mesh_revision;
    request.domain_revision = receipt.source_revision.domain_revision;
    request.commit_revision = receipt.source_revision.commit_revision;
    request.store_logical_hash = receipt.store_identity.visible_hash;
    request.expected_hierarchy_hash = receipt.store_identity.visible_hash;
    request.committed_snapshot_published = true;
    request.has_pending_work = false;
    SurfacePaintCompatibilityBarrierToken reconstructed;
    return surface_paint_rebase_compatibility_barrier_token(request, barrier,
        expected_facet_count, reconstructed) == SurfacePaintCompatibilityResult::Success &&
        reconstructed == barrier;
}

bool GpuPaintAuthorityProjectRegistry::valid_compatibility_receipt(
    const GpuPaintAuthorityModelVolumeKey& key,
    uint32_t expected_facet_count,
    const GpuPaintAuthorityCompatibilityReceipt& receipt)
{
    if (receipt.proof_kind == GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin)
        return gpu_paint_exact_import_origin_receipt_valid(key, expected_facet_count, receipt);
    const SurfacePaintCompatibilityBarrierToken& barrier = receipt.barrier;
    if (receipt.proof_kind != GpuPaintAuthorityCompatibilityProofKind::FullTopology ||
        receipt.receipt_version !=
            kGpuPaintAuthorityCompatibilityReceiptVersion ||
        expected_facet_count == 0u || receipt.annotation_token == 0u ||
        receipt.store_identity.identity_version !=
            kSurfacePaintSparseStructuralHashVersion ||
        receipt.store_identity.visible_hash == 0u ||
        receipt.source_topology_hash == 0u || receipt.topology == nullptr ||
        receipt.canonical_topology == nullptr ||
        receipt.topology->topology_version !=
            kSurfacePaintCompatibilityTopologyVersion ||
        receipt.topology->facet_count != expected_facet_count ||
        receipt.topology->facet_edges.size() !=
            static_cast<size_t>(expected_facet_count) * 3u ||
        receipt.canonical_topology->facet_count != expected_facet_count ||
        receipt.canonical_topology->canonical.size() !=
            static_cast<size_t>(expected_facet_count) * 3u ||
        receipt.canonical_topology->hash != receipt.source_topology_hash ||
        barrier.barrier_version != kSurfacePaintCompatibilityBarrierVersion ||
        barrier.volume_id != key.volume_id ||
        barrier.mesh_revision != receipt.source_revision.mesh_revision ||
        barrier.domain_revision != receipt.source_revision.domain_revision ||
        barrier.commit_revision != receipt.source_revision.commit_revision ||
        barrier.store_logical_hash != receipt.store_identity.visible_hash ||
        barrier.hierarchy_hash != receipt.store_identity.visible_hash ||
        barrier.materialization_plan_hash == 0u ||
        barrier.facet_count != expected_facet_count || barrier.input_hash == 0u)
        return false;
    return true;
}

bool GpuPaintAuthorityProjectRegistry::compatibility_receipts_equal(
    const GpuPaintAuthorityCompatibilityReceipt& lhs,
    const GpuPaintAuthorityCompatibilityReceipt& rhs)
{
    // Topology owners may be independently allocated immutable copies. Their
    // sealed hash and shape, not shared_ptr address, define receipt identity.
    if (lhs.proof_kind != rhs.proof_kind) return false;
    if (lhs.proof_kind == GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin)
        return lhs.receipt_version == rhs.receipt_version &&
            lhs.source_revision == rhs.source_revision && lhs.store_identity == rhs.store_identity &&
            lhs.annotation_token == rhs.annotation_token && lhs.barrier == rhs.barrier &&
            !lhs.topology && !rhs.topology && !lhs.canonical_topology && !rhs.canonical_topology &&
            !lhs.source_topology_hash && !rhs.source_topology_hash &&
            !lhs.composed_projection && !rhs.composed_projection;
    return lhs.proof_kind == GpuPaintAuthorityCompatibilityProofKind::FullTopology &&
           lhs.receipt_version == rhs.receipt_version &&
           lhs.source_revision == rhs.source_revision &&
           lhs.store_identity == rhs.store_identity &&
           lhs.annotation_token == rhs.annotation_token &&
           lhs.barrier == rhs.barrier &&
           lhs.source_topology_hash == rhs.source_topology_hash &&
           lhs.composed_projection == rhs.composed_projection &&
           lhs.topology != nullptr && rhs.topology != nullptr &&
           lhs.canonical_topology != nullptr &&
           rhs.canonical_topology != nullptr &&
           lhs.topology->topology_version == rhs.topology->topology_version &&
           lhs.topology->facet_count == rhs.topology->facet_count &&
           lhs.topology->facet_edges.size() ==
               rhs.topology->facet_edges.size() &&
           lhs.canonical_topology->facet_count ==
               rhs.canonical_topology->facet_count &&
           lhs.canonical_topology->canonical.size() ==
               rhs.canonical_topology->canonical.size() &&
           lhs.canonical_topology->hash ==
               rhs.canonical_topology->hash;
}

bool GpuPaintAuthorityProjectRegistry::canonical_page_matches(
    const VolumeOwner& owner, const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity) noexcept
{
    if (!owner.canonical_page_owner || owner.canonical_store ||
        owner.canonical_page_identity != identity)
        return false;
    const auto current = owner.canonical_page_owner->current();
    if (!current || current->logical_revision() != revision || !current->valid() || !current->page_backed() ||
        (!owner.canonical_page_owner->page_authority_active() &&
         (!owner.canonical_page_proof.origin_checkpoint || !retained_origin_kind(*current, current->page_baseline())))) return false;
    if (owner.canonical_page_value.lock() == current) return true;
    // A storage-only cold adoption can retire the original value and archive.
    // Preserve the exact control-block proof, not a strong raw archive. These
    // are the same origin/source/tree and scalar checks used by cold rebind.
    const auto baseline = current->page_baseline();
    const auto& proof = owner.canonical_page_proof;
    return baseline.valid() && baseline.archive &&
        (baseline.page_authority || (proof.origin_checkpoint && retained_origin_kind(*current, baseline))) &&
        baseline.version == proof.version && baseline.revision == proof.revision &&
        baseline.semantic_identity == proof.semantic_identity && baseline.root_count == proof.root_count &&
        baseline.default_state == proof.default_state &&
        (!baseline.compatibility_identity_available || baseline.compatibility_identity == identity) &&
        (same_weak_owner(baseline.archive, proof.archive) ||
         same_weak_owner(baseline.archive->cold_origin, proof.archive)) &&
        same_weak_owner(baseline.canonical_source, proof.canonical_source) &&
        same_weak_owner(baseline_semantic_tree(baseline), proof.semantic_tree);
}

bool GpuPaintAuthorityProjectRegistry::page_proof_matches(
    const VolumeOwner::PageProof& proof, const GpuPaintCanonicalPageBaseline& baseline,
    const SurfacePaintSparseStructuralIdentity& identity) noexcept
{
    return baseline.valid() && baseline.version == proof.version &&
        baseline.revision == proof.revision && baseline.semantic_identity == proof.semantic_identity &&
        baseline.root_count == proof.root_count && baseline.default_state == proof.default_state &&
        (!baseline.compatibility_identity_available || baseline.compatibility_identity == identity) &&
        (same_weak_owner(baseline.archive, proof.archive) ||
         (baseline.archive && same_weak_owner(baseline.archive->cold_origin, proof.archive))) &&
        same_weak_owner(baseline.canonical_source, proof.canonical_source) &&
        same_weak_owner(baseline_semantic_tree(baseline), proof.semantic_tree);
}

SurfacePaintAuthorityObligationStatus
GpuPaintAuthorityProjectRegistry::resolve_retained_page_proof(
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    const std::weak_ptr<const GpuPaintCanonicalStoreValue>& original,
    const VolumeOwner::PageProof& proof,
    const SurfacePaintSparseStructuralIdentity& identity,
    std::shared_ptr<const GpuPaintCanonicalStoreValue>& out_value)
{
    using Status = SurfacePaintAuthorityObligationStatus;
    if (!owner || owner->page_authority_circuit_broken()) return Status::StoreIdentityMismatch;
    const auto qualify = [&](const std::shared_ptr<const GpuPaintCanonicalStoreValue>& value) {
        if (!value || !value->valid() || !value->page_backed() ||
            !page_proof_matches(proof, value->page_baseline(), identity)) return Status::NotApplicable;
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline retained;
        GpuPaintCanonicalStoreShadowReport report;
        const auto prepared = owner->prepare_page_history_transition_to_value(value, preflight, retained, report);
        if (prepared == GpuPaintCanonicalStoreShadowStatus::Stale) return Status::PendingWork;
        if (prepared == GpuPaintCanonicalStoreShadowStatus::AllocationFailed) return Status::AllocationFailure;
        // Return only an actual retained value, not a stale object whose cold
        // replacement was resolved by the preflight. The bounded scan below
        // selects that replacement without keeping its old raw archive alive.
        return prepared == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && preflight.armed() &&
            page_proof_matches(proof, retained, identity) && same_page_baseline(value->page_baseline(), retained) ?
                Status::Ready : Status::NotApplicable;
    };
    auto value = original.lock();
    auto status = qualify(value);
    if (status == Status::Ready) { out_value = std::move(value); return status; }
    if (status == Status::PendingWork || status == Status::AllocationFailure) return status;
    value = owner->retained_page_value_with_compatibility_identity(identity);
    status = qualify(value);
    if (status == Status::Ready) { out_value = std::move(value); return status; }
    if (status == Status::PendingWork || status == Status::AllocationFailure) return status;
    value.reset();

    // CPU projection can replace a Page value while intentionally retaining
    // compatibility_identity_available=false. Its original receipt/archive/
    // source/tree and complete revision proof still identify the exact history
    // value. Enumerate only the official, bounded, epoch-fenced branch; a same
    // semantic hash or a caller-authored cold link is never sufficient.
    GpuPaintCanonicalPageHistorySnapshot snapshot;
    const auto captured = owner->capture_page_history_snapshot(owner->current(), snapshot);
    if (captured == GpuPaintCanonicalStoreShadowStatus::Stale) return Status::PendingWork;
    if (captured == GpuPaintCanonicalStoreShadowStatus::AllocationFailed) return Status::AllocationFailure;
    if (captured != GpuPaintCanonicalStoreShadowStatus::HistoryPrepared) return Status::StoreIdentityMismatch;
    for (const auto& candidate : snapshot.values()) {
        if (!candidate || !candidate->valid() || !candidate->page_backed() ||
            !page_proof_matches(proof, candidate->page_baseline(), identity)) continue;
        if (value && value != candidate) return Status::StoreIdentityMismatch;
        value = candidate;
    }
    if (!value) return Status::StoreIdentityMismatch;
    status = qualify(value);
    if (status != Status::Ready)
        return status == Status::NotApplicable ? Status::StoreIdentityMismatch : status;
    if (!owner->page_history_snapshot_is_current(snapshot)) return Status::PendingWork;
    out_value = std::move(value);
    return Status::Ready;
}

bool GpuPaintAuthorityProjectRegistry::retained_published_page_matches(
    const VolumeOwner& owner, const GpuPaintAuthorityModelVolumeKey& key,
    uint32_t facet_count, const SurfacePaintAuthorityObligationRecord& record,
    SurfacePaintAuthorityObligationStatus* out_failure)
{
    if (out_failure) *out_failure = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
    if (!owner.canonical_page_owner || owner.canonical_store ||
        owner.canonical_page_owner->page_authority_circuit_broken() ||
        owner.canonical_page_identity != record.store_identity ||
        record.route != SurfacePaintAuthorityRoute::Published || record.mesh_hash != key.mesh_hash ||
        !compatibility_history_aligned(owner) || owner.compatibility_history.empty() ||
        !owner.compatibility_history.front()) return false;
    const auto& receipt = *owner.compatibility_history.front();
    if (receipt.source_revision != record.store_revision || receipt.store_identity != record.store_identity ||
        receipt.barrier != record.barrier || receipt.annotation_token != record.annotation_token ||
        !valid_compatibility_receipt(key, facet_count, receipt)) return false;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> value;
    const auto resolved = resolve_retained_page_proof(owner.canonical_page_owner,
        owner.canonical_page_value, owner.canonical_page_proof, record.store_identity, value);
    if (resolved != SurfacePaintAuthorityObligationStatus::Ready) {
        if (out_failure) *out_failure = resolved;
        return false;
    }
    if (!value || value->logical_revision() != record.store_revision) return false;
    GpuPaintCanonicalStoreHistoryPreflight preflight;
    GpuPaintCanonicalPageBaseline retained;
    GpuPaintCanonicalStoreShadowReport report;
    const auto prepared = owner.canonical_page_owner->prepare_page_history_transition_to_value(value, preflight, retained, report);
    if (prepared != GpuPaintCanonicalStoreShadowStatus::HistoryPrepared || !preflight.armed()) {
        if (out_failure && prepared == GpuPaintCanonicalStoreShadowStatus::Stale)
            *out_failure = SurfacePaintAuthorityObligationStatus::PendingWork;
        if (out_failure && prepared == GpuPaintCanonicalStoreShadowStatus::AllocationFailed)
            *out_failure = SurfacePaintAuthorityObligationStatus::AllocationFailure;
        return false;
    }
    // The owner may already point to another Undo/Redo value. Validate the old
    // Published proof against its retained value, including a physical cold
    // origin, rather than requiring the old value to remain current.
    const bool exact = retained.root_count == facet_count && retained.revision == record.store_revision &&
        page_proof_matches(owner.canonical_page_proof, retained, record.store_identity);
    if (exact && out_failure) *out_failure = SurfacePaintAuthorityObligationStatus::Ready;
    return exact;
}

const GpuPaintAuthorityCompatibilityReceipt*
GpuPaintAuthorityProjectRegistry::source_annotation_for_history(
    const VolumeOwner& owner, const GpuPaintAuthorityModelVolumeKey& key,
    const GpuPaintCanonicalPageBaseline& target, uint64_t annotation_token)
{
    const auto& seed = owner.source_annotation;
    if (!seed || !target.canonical_source || !same_weak_owner(seed->source, target.canonical_source) ||
        seed->source.lock() != target.canonical_source)
        return nullptr;
    const auto& receipt = seed->receipt;
    return receipt.annotation_token == annotation_token &&
        receipt.source_revision.mesh_revision == target.revision.mesh_revision &&
        receipt.source_revision.domain_revision == target.revision.domain_revision &&
        receipt.source_revision.commit_revision < target.revision.commit_revision &&
        valid_compatibility_receipt(key, target.root_count, receipt) ? &receipt : nullptr;
}

// Undo may retain the last publication on Redo, or a new stroke may have
// discarded that future. Neither case may infer a predecessor from a revision
// number alone. The sealed current candidate publishes its own exact value.
SurfacePaintAuthorityObligationStatus
GpuPaintAuthorityProjectRegistry::prepare_page_history_claim(
    const VolumeOwner& owner, const GpuPaintAuthorityModelVolumeKey& key,
    const SurfacePaintAuthorityObligationRecord& previous_record,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& page_owner,
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& current_value,
    const GpuPaintCanonicalPageBaseline& baseline, uint64_t current_annotation_token,
    GpuPaintCanonicalPageHistorySnapshot& out_snapshot)
{
    using Status = SurfacePaintAuthorityObligationStatus;
    if (!current_annotation_token || !owner.canonical_page_owner || owner.canonical_store ||
        !same_weak_owner(owner.canonical_page_owner, page_owner) ||
        previous_record.route != SurfacePaintAuthorityRoute::Published ||
        previous_record.mesh_hash != key.mesh_hash ||
        owner.canonical_page_identity != previous_record.store_identity ||
        !compatibility_history_aligned(owner) || !owner.compatibility_history.front() ||
        !current_value || !current_value->authority_eligible() || !baseline.receipt ||
        baseline.receipt->provenance() != GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingCandidate ||
        current_value->evidence_revision() != baseline.revision ||
        baseline.revision.mesh_revision != previous_record.store_revision.mesh_revision ||
        baseline.revision.domain_revision != previous_record.store_revision.domain_revision ||
        baseline.revision.stroke_id == previous_record.store_revision.stroke_id)
        return Status::NotApplicable;
    const auto actual = current_value->page_baseline();
    if (!same_page_baseline(actual, baseline) ||
        !same_weak_owner(actual.receipt, baseline.receipt) ||
        !same_weak_owner(actual.archive, baseline.archive) ||
        !same_weak_owner(actual.canonical_source, baseline.canonical_source) ||
        !same_weak_owner(baseline_semantic_tree(actual), baseline_semantic_tree(baseline)))
        return Status::NotApplicable;
    const auto& previous_receipt = *owner.compatibility_history.front();
    const auto& future_proof = owner.canonical_page_proof;
    if (previous_receipt.source_revision != previous_record.store_revision ||
        previous_receipt.store_identity != previous_record.store_identity ||
        previous_receipt.barrier != previous_record.barrier ||
        previous_receipt.annotation_token != previous_record.annotation_token ||
        !valid_compatibility_receipt(key, baseline.root_count, previous_receipt) ||
        future_proof.version != baseline.version || future_proof.root_count != baseline.root_count ||
        future_proof.default_state != baseline.default_state ||
        future_proof.revision != previous_record.store_revision || !future_proof.semantic_identity.valid())
        return Status::NotApplicable;

    GpuPaintCanonicalPageHistorySnapshot snapshot;
    const auto captured = page_owner->capture_page_history_snapshot(current_value, snapshot);
    if (captured == GpuPaintCanonicalStoreShadowStatus::AllocationFailed)
        return Status::AllocationFailure;
    if (captured == GpuPaintCanonicalStoreShadowStatus::Stale)
        return Status::PendingWork;
    if (captured != GpuPaintCanonicalStoreShadowStatus::HistoryPrepared)
        return Status::NotApplicable;
    const auto& history = snapshot.values();
    const size_t cursor = snapshot.cursor();
    if (history.size() < 2u || cursor >= history.size() || history[cursor] != current_value)
        return Status::NotApplicable;
    const bool has_redo = cursor + 1u < history.size();
    bool published_on_redo = false;
    for (size_t i = 0; i < history.size(); ++i) {
        const auto& value = history[i];
        if (!value || !value->valid() || !value->page_backed())
            return Status::NotApplicable;
        const auto page = value->page_baseline();
        const bool check_edge = i != 0u && i >= cursor && !published_on_redo;
        if (page_proof_matches(future_proof, page, previous_record.store_identity)) {
            // A retained publication must be the exact, unique successor on
            // this branch. It need not be the very next stroke.
            if (i <= cursor || published_on_redo) return Status::NotApplicable;
            published_on_redo = true;
        }
        // Check the edge into the target and each edge up to that successor.
        // The oldest retained target may have lost its own predecessor.
        if (!check_edge) continue;
        const auto prev = history[i - 1u]->page_baseline();
        if (!prev.valid() || !page.valid() || !page.receipt ||
            prev.root_count != baseline.root_count || page.root_count != baseline.root_count ||
            prev.default_state != baseline.default_state || page.default_state != baseline.default_state ||
            prev.revision.mesh_revision != baseline.revision.mesh_revision ||
            prev.revision.domain_revision != baseline.revision.domain_revision ||
            page.revision.mesh_revision != baseline.revision.mesh_revision ||
            page.revision.domain_revision != baseline.revision.domain_revision ||
            !same_weak_owner(prev.canonical_source, baseline.canonical_source) ||
            !same_weak_owner(page.canonical_source, baseline.canonical_source) ||
            page.receipt->base_commit_revision() != prev.revision.commit_revision ||
            prev.revision.commit_revision == UINT64_MAX ||
            page.revision.commit_revision != prev.revision.commit_revision + 1u ||
            page.receipt->predecessor_page_semantic_identity() != prev.semantic_identity)
            return Status::NotApplicable;
    }
    if (has_redo != published_on_redo) return Status::NotApplicable;

    // The restored Model must still name a verified predecessor. A source
    // credential proves only the annotation, never an evicted Page target.
    size_t model_source = history.size();
    for (const auto& checkpoint : owner.page_checkpoints) {
        if (checkpoint.receipt.annotation_token != current_annotation_token ||
            !valid_compatibility_receipt(key, baseline.root_count, checkpoint.receipt))
            continue;
        for (size_t index = 0u; index < cursor; ++index) {
            const auto retained = history[index]->page_baseline();
            if (!page_proof_matches(checkpoint.proof, retained, checkpoint.receipt.store_identity) ||
                checkpoint.receipt.source_revision != retained.revision)
                continue;
            if (model_source != history.size() && model_source != index)
                return Status::NotApplicable;
            model_source = index;
        }
    }
    if (model_source == history.size() &&
        !source_annotation_for_history(owner, key, baseline, current_annotation_token))
        return Status::NotApplicable;
    if (!page_owner->page_history_snapshot_is_current(snapshot))
        return Status::PendingWork;
    out_snapshot = std::move(snapshot);
    return Status::Applied;
}
void GpuPaintAuthorityProjectRegistry::remember_page_checkpoint(
    VolumeOwner& owner, const GpuPaintAuthorityCompatibilityReceipt& receipt)
{
    if (!owner.canonical_page_owner) return;
    const auto value = owner.canonical_page_owner->current();
    if (!value || value->logical_revision() != receipt.source_revision) return;
    auto& checkpoints = owner.page_checkpoints;
    const auto baseline = value->page_baseline();
    VolumeOwner::PageProof proof;
    proof.origin_checkpoint = owner.canonical_page_proof.origin_checkpoint;
    proof.version = baseline.version; proof.root_count = baseline.root_count;
    proof.revision = baseline.revision; proof.semantic_identity = baseline.semantic_identity;
    proof.default_state = baseline.default_state; proof.archive = baseline.archive;
    proof.canonical_source = baseline.canonical_source; proof.semantic_tree = baseline_semantic_tree(baseline);
    // Weak entries are bounded below even after value replacement/eviction.
    // Keep their source proof so cold adoption or CPU upgrades do not silently
    // erase a still-retained and previously Published history target.
    for (auto& item : checkpoints) {
        if (item.value.lock() != value && !page_proof_matches(item.proof, baseline, receipt.store_identity)) continue;
        if (compatibility_receipts_equal(item.receipt, receipt)) {
            item.value = value; item.proof = proof;
            return;
        }
        if (item.receipt.source_revision == receipt.source_revision &&
            item.receipt.store_identity == receipt.store_identity &&
            item.receipt.annotation_token == receipt.annotation_token) {
            item.value = value; item.receipt = receipt; item.proof = proof;
            return;
        }
    }
    size_t limit = std::min(owner.canonical_page_owner->history_horizon(),
        kGpuPaintCanonicalStoreShadowHistoryHorizon) + 1u;
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    // Exercise recovery without the previous publication as a fallback.
    if (PageHoverTest::history_recovery_for_test().project) limit = 1u;
#endif
    if (checkpoints.size() >= limit)
        checkpoints.erase(checkpoints.begin(), checkpoints.begin() + (checkpoints.size() - limit + 1u));
    checkpoints.push_back({value, receipt, proof.origin_checkpoint, std::move(proof)});
}

bool GpuPaintAuthorityProjectRegistry::compatibility_history_aligned(
    const VolumeOwner& owner)
{
    if (owner.canonical_page_owner)
        return !owner.canonical_store && owner.compatibility_history.size() == 1u &&
            owner.compatibility_history_cursor == 0u;
    if (!owner.canonical_store.has_value())
        return owner.compatibility_history.empty() &&
               owner.compatibility_history_cursor == 0u;
    const SurfacePaintSparseStructuralStore& store =
        owner.canonical_store->store;
    const size_t undo_depth = store.undo_depth();
    const size_t redo_depth = store.redo_depth();
    if (undo_depth > store.history_horizon() ||
        redo_depth > store.history_horizon() - undo_depth ||
        undo_depth > std::numeric_limits<size_t>::max() - redo_depth)
        return false;
    const size_t transition_count = undo_depth + redo_depth;
    return transition_count < std::numeric_limits<size_t>::max() &&
           owner.compatibility_history.size() == transition_count + 1u &&
           owner.compatibility_history_cursor == undo_depth;
}

void GpuPaintAuthorityProjectRegistry::reset_compatibility_history(
    VolumeOwner& owner,
    const GpuPaintSparseHierarchyStoreOwner& canonical_store)
{
    const size_t undo_depth = canonical_store.store.undo_depth();
    const size_t redo_depth = canonical_store.store.redo_depth();
    if (undo_depth > canonical_store.store.history_horizon() ||
        redo_depth > canonical_store.store.history_horizon() - undo_depth ||
        undo_depth > std::numeric_limits<size_t>::max() - redo_depth ||
        undo_depth + redo_depth == std::numeric_limits<size_t>::max())
        throw std::bad_alloc();
    owner.compatibility_history.assign(undo_depth + redo_depth + 1u,
                                       std::nullopt);
    owner.compatibility_history_cursor = undo_depth;
}

void GpuPaintAuthorityProjectRegistry::reconcile_compatibility_history(
    VolumeOwner& owner,
    const GpuPaintSparseHierarchyStoreOwner& canonical_store)
{
    if (!owner.canonical_store.has_value() ||
        !compatibility_history_aligned(owner)) {
        reset_compatibility_history(owner, canonical_store);
        return;
    }

    const GpuPaintSparseHierarchyStoreOwner& previous_owner =
        *owner.canonical_store;
    const SurfacePaintSparseStructuralStore& previous = previous_owner.store;
    const SurfacePaintSparseStructuralStore& next = canonical_store.store;
    const size_t previous_undo = previous.undo_depth();
    const size_t previous_redo = previous.redo_depth();
    const size_t next_undo = next.undo_depth();
    const size_t next_redo = next.redo_depth();

    const bool same_owner_shape =
        previous_owner.bridge_version == canonical_store.bridge_version &&
        previous_owner.facet_count == canonical_store.facet_count &&
        previous.history_horizon() == next.history_horizon();
    const bool same_value = same_owner_shape &&
        previous.revision() == next.revision() &&
        previous.identity() == next.identity() &&
        previous_undo == next_undo && previous_redo == next_redo;
    if (same_value)
        return;

    const SurfacePaintRevision& previous_revision = previous.revision();
    const SurfacePaintRevision& next_revision = next.revision();
    const bool revision_advanced_once = same_owner_shape &&
        previous_revision.mesh_revision == next_revision.mesh_revision &&
        previous_revision.domain_revision == next_revision.domain_revision &&
        previous_revision.commit_revision !=
            std::numeric_limits<uint64_t>::max() &&
        next_revision.commit_revision ==
            previous_revision.commit_revision + 1u;
    if (!revision_advanced_once) {
        reset_compatibility_history(owner, canonical_store);
        return;
    }

    const bool undo_step = previous_undo != 0u &&
        next_undo + 1u == previous_undo &&
        next_redo == previous_redo + 1u;
    const bool redo_step = previous_redo != 0u &&
        next_undo == previous_undo + 1u &&
        next_redo + 1u == previous_redo;
    if (undo_step || redo_step) {
        const size_t target_cursor = next_undo;
        if (next_revision.stroke_id != previous_revision.stroke_id ||
            target_cursor >= owner.compatibility_history.size() ||
            (owner.compatibility_history[target_cursor].has_value() &&
             owner.compatibility_history[target_cursor]->store_identity !=
                 next.identity())) {
            reset_compatibility_history(owner, canonical_store);
            return;
        }
        owner.compatibility_history_cursor = target_cursor;
        return;
    }

    // A normal forward publication truncates the old redo tail, appends one
    // as-yet-unpublished receipt slot, then drops the same expired prefix as
    // the bounded structural Store.
    const size_t expected_next_undo = std::min(
        previous_undo + 1u, next.history_horizon());
    const bool forward_step = next_redo == 0u &&
        next_undo == expected_next_undo &&
        next_revision.stroke_id >= previous_revision.stroke_id;
    if (!forward_step) {
        reset_compatibility_history(owner, canonical_store);
        return;
    }

    owner.compatibility_history.resize(previous_undo + 1u);
    owner.compatibility_history.emplace_back(std::nullopt);
    const size_t required_size = next_undo + 1u;
    if (owner.compatibility_history.size() > required_size) {
        const size_t expired =
            owner.compatibility_history.size() - required_size;
        owner.compatibility_history.erase(
            owner.compatibility_history.begin(),
            owner.compatibility_history.begin() +
                static_cast<std::ptrdiff_t>(expired));
    }
    if (owner.compatibility_history.size() != required_size) {
        reset_compatibility_history(owner, canonical_store);
        return;
    }
    owner.compatibility_history_cursor = next_undo;
}

bool GpuPaintAuthorityProjectRegistry::rebase_compatibility_receipt(
    const GpuPaintAuthorityModelVolumeKey& key,
    const GpuPaintSparseHierarchyStoreOwner& canonical_store,
    const GpuPaintAuthorityCompatibilityReceipt& receipt,
    SurfacePaintCompatibilityBarrierToken& out_barrier)
{
    if (receipt.proof_kind != GpuPaintAuthorityCompatibilityProofKind::FullTopology ||
        !canonical_store.initialized || canonical_store.facet_count == 0u ||
        !valid_compatibility_receipt(key, canonical_store.facet_count,
                                     receipt) ||
        canonical_store.store.identity() != receipt.store_identity ||
        receipt.source_revision.mesh_revision !=
            canonical_store.store.revision().mesh_revision ||
        receipt.source_revision.domain_revision !=
            canonical_store.store.revision().domain_revision)
        return false;

    const SurfacePaintRevision& revision = canonical_store.store.revision();
    SurfacePaintCompatibilityBarrierRequest request;
    request.volume_id = key.volume_id;
    request.mesh_revision = revision.mesh_revision;
    request.domain_revision = revision.domain_revision;
    request.commit_revision = revision.commit_revision;
    request.store_logical_hash = receipt.store_identity.visible_hash;
    request.expected_hierarchy_hash = receipt.store_identity.visible_hash;
    request.committed_snapshot_published = true;
    request.has_pending_work = false;
    SurfacePaintCompatibilityBarrierToken candidate;
    if (surface_paint_rebase_compatibility_barrier_token(
            request, receipt.barrier, canonical_store.facet_count,
            candidate) != SurfacePaintCompatibilityResult::Success)
        return false;
    out_barrier = candidate;
    return true;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::map_core_status(
    SurfacePaintAuthorityObligationStatus core,
    GpuPaintAuthorityProjectReport& report) const
{
    report.core_status = core;
    switch (core) {
    case SurfacePaintAuthorityObligationStatus::Applied:
        report.status = GpuPaintAuthorityProjectStatus::Applied;
        break;
    case SurfacePaintAuthorityObligationStatus::NoChange:
        report.status = GpuPaintAuthorityProjectStatus::NoChange;
        break;
    case SurfacePaintAuthorityObligationStatus::Ready:
        report.status = GpuPaintAuthorityProjectStatus::Ready;
        break;
    case SurfacePaintAuthorityObligationStatus::NotApplicable:
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        break;
    default:
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        break;
    }
    return report.status;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::reset_project(
    uint64_t project_identity,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = project_identity;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (project_identity == kGpuPaintAuthorityInvalidProjectIdentity) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (project_identity == m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::NoChange;
        out_report = report;
        return report.status;
    }
    // Both values are empty/private at this point; swap publication is noexcept.
    SurfacePaintAuthorityObligationRegistry empty_registry;
    std::map<uint64_t, VolumeOwner> empty_owners;
    m_registry = std::move(empty_registry);
    m_volume_owners.swap(empty_owners);
    m_legacy_conversions.clear();
    m_project_identity = project_identity;
    report.status = GpuPaintAuthorityProjectStatus::Applied;
    out_report = report;
    return report.status;
}

bool GpuPaintAuthorityProjectRegistry::retire_native_owners(uint64_t project_identity) noexcept
{
    if (!on_owner_thread() || m_project_identity != project_identity) return false;
    m_registry = SurfacePaintAuthorityObligationRegistry{};
    m_volume_owners.clear();
    for (auto& item : m_legacy_conversions) {
        auto& receipt = item.second;
        receipt.suspended_owner.reset();
        receipt.suspended_record.reset();
        receipt.suspended_history = {};
        receipt.prepared_original_selector.reset();
        receipt.transitions.clear();
        receipt.predecessors.clear();
    }
    return true;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::clear_project(
    uint64_t expected_project_identity,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = expected_project_identity;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (expected_project_identity == kGpuPaintAuthorityInvalidProjectIdentity ||
        expected_project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    SurfacePaintAuthorityObligationRegistry empty_registry;
    std::map<uint64_t, VolumeOwner> empty_owners;
    m_registry = std::move(empty_registry);
    m_volume_owners.swap(empty_owners);
    m_legacy_conversions.clear();
    m_project_identity = kGpuPaintAuthorityInvalidProjectIdentity;
    report.status = GpuPaintAuthorityProjectStatus::Applied;
    out_report = report;
    return report.status;
}

GpuPaintAuthorityProjectStatus GpuPaintAuthorityProjectRegistry::claim(
    const GpuPaintAuthorityProjectClaim& request,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = request.key.project_identity;
    report.first_failed_object_id = request.key.object_id;
    report.first_failed_volume_id = request.key.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (!valid_key(request.key) ||
        !key_matches_claim(request.key, request.authority)) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (request.key.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    const auto found = m_volume_owners.find(request.key.volume_id);
    if (found != m_volume_owners.end() &&
        (found->second.object_id != request.key.object_id ||
         found->second.mesh_hash != request.key.mesh_hash)) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }

    try {
        std::map<uint64_t, VolumeOwner> candidate = m_volume_owners;
        VolumeOwner& candidate_owner = candidate[request.key.volume_id];
        candidate_owner.object_id = request.key.object_id;
        candidate_owner.mesh_hash = request.key.mesh_hash;
        // A newer claim without an accompanying canonical Store may never
        // retain the preceding revision's value under the new obligation.
        const bool same_store = found != m_volume_owners.end() && found->second.canonical_store &&
            found->second.canonical_store->store.revision() == request.authority.store_revision &&
            found->second.canonical_store->store.identity() == request.authority.store_identity;
        const bool same_page = found != m_volume_owners.end() && canonical_page_matches(found->second,
            request.authority.store_revision, request.authority.store_identity);
        if (!same_store && !same_page) {
            candidate_owner.canonical_store.reset();
            candidate_owner.canonical_page_owner.reset();
            candidate_owner.canonical_page_value.reset();
            candidate_owner.canonical_page_identity = {};
            candidate_owner.canonical_page_proof = {};
            candidate_owner.page_checkpoints.clear();
            candidate_owner.source_annotation.reset();
            candidate_owner.compatibility_history.clear();
            candidate_owner.compatibility_history_cursor = 0u;
        }
        const SurfacePaintAuthorityObligationStatus core =
            m_registry.claim(request.authority);
        const GpuPaintAuthorityProjectStatus status =
            map_core_status(core, report);
        if (status == GpuPaintAuthorityProjectStatus::Applied ||
            status == GpuPaintAuthorityProjectStatus::NoChange)
            m_volume_owners.swap(candidate);
        out_report = report;
        return status;
    } catch (const std::bad_alloc&) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::AllocationFailure;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::claim_canonical_store(
    const GpuPaintAuthorityProjectClaim& request,
    const GpuPaintSparseHierarchyStoreOwner& canonical_store,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = request.key.project_identity;
    report.first_failed_object_id = request.key.object_id;
    report.first_failed_volume_id = request.key.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (!valid_key(request.key) ||
        !key_matches_claim(request.key, request.authority) ||
        !canonical_store.initialized || canonical_store.facet_count == 0u ||
        canonical_store.store.node_budget() == 0u ||
        canonical_store.store.revision() != request.authority.store_revision ||
        canonical_store.store.identity() != request.authority.store_identity) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (request.key.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    const auto found = m_volume_owners.find(request.key.volume_id);
    if (found != m_volume_owners.end() &&
        (found->second.object_id != request.key.object_id ||
         found->second.mesh_hash != request.key.mesh_hash)) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }

    // A Page-backed epoch cannot be replaced by an unbound selection Store.
    // Its verified projection must preserve the Page history through the
    // explicit claim_canonical_page_projection() entry point.
    if (found != m_volume_owners.end() && found->second.canonical_page_owner) {
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        report.core_status = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        out_report = report; return report.status;
    }

    try {
        // Store slots share immutable COW owners; the map/registry copies are
        // still private. Live values are not touched until all validation and
        // allocation succeeds.
        SurfacePaintAuthorityObligationRegistry candidate_registry = m_registry;
        std::map<uint64_t, VolumeOwner> candidate_owners = m_volume_owners;
        const SurfacePaintAuthorityObligationStatus core =
            candidate_registry.claim(request.authority);
        const GpuPaintAuthorityProjectStatus status =
            map_core_status(core, report);
        if (status != GpuPaintAuthorityProjectStatus::Applied &&
            status != GpuPaintAuthorityProjectStatus::NoChange) {
            out_report = report;
            return status;
        }
        VolumeOwner& owner = candidate_owners[request.key.volume_id];
        owner.object_id = request.key.object_id;
        owner.mesh_hash = request.key.mesh_hash;
        reconcile_compatibility_history(owner, canonical_store);
        owner.canonical_store.emplace(canonical_store);
        owner.canonical_page_owner.reset();
        owner.source_annotation.reset();
        owner.canonical_page_value.reset();
        owner.canonical_page_identity = {};
        owner.canonical_page_proof = {};
        owner.page_checkpoints.clear();

        m_registry.swap(candidate_registry);
        m_volume_owners.swap(candidate_owners);
        out_report = report;
        return status;
    } catch (const std::bad_alloc&) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::AllocationFailure;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }
}

GpuPaintAuthorityProjectStatus GpuPaintAuthorityProjectRegistry::claim_canonical_page(
    const GpuPaintAuthorityProjectClaim& request,
    std::shared_ptr<GpuPaintCanonicalStoreOwner> page_owner,
    const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintHierarchyCompatibilityCandidate& candidate,
    GpuPaintAuthorityProjectReport& out_report, uint64_t current_annotation_token)
{
    return claim_canonical_page_impl(request, std::move(page_owner), baseline,
        candidate, nullptr, nullptr, current_annotation_token, out_report);
}

GpuPaintAuthorityProjectStatus GpuPaintAuthorityProjectRegistry::claim_canonical_page_projection(
    const GpuPaintAuthorityProjectClaim& request,
    std::shared_ptr<GpuPaintCanonicalStoreOwner> page_owner,
    const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintSparseHierarchyStoreOwner& projected_store,
    const GpuPaintHierarchyCompatibilityCandidate& candidate,
    uint64_t current_annotation_token, GpuPaintAuthorityProjectReport& out_report,
    const GpuPaintPageStoreProjectionWitness* projection_witness)
{
    return claim_canonical_page_impl(request, std::move(page_owner), baseline,
        candidate, &projected_store, projection_witness, current_annotation_token, out_report);
}

GpuPaintAuthorityProjectStatus GpuPaintAuthorityProjectRegistry::claim_canonical_page_impl(
    const GpuPaintAuthorityProjectClaim& request,
    std::shared_ptr<GpuPaintCanonicalStoreOwner> page_owner,
    const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintHierarchyCompatibilityCandidate& candidate,
    const GpuPaintSparseHierarchyStoreOwner* projected_store,
    const GpuPaintPageStoreProjectionWitness* projection_witness,
    uint64_t current_annotation_token, GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = request.key.project_identity;
    report.first_failed_object_id = request.key.object_id;
    report.first_failed_volume_id = request.key.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report; return report.status;
    }
    // valid_key binds every supported annotation to this registry's own partition.
    // Page publication uses the same exact authority proofs for all four painters.
    if (!valid_key(request.key) || !key_matches_claim(request.key, request.authority) ||
        !page_owner || page_owner->page_authority_circuit_broken() ||
        !baseline.valid() || baseline.default_state == SurfacePaintState::Inherited ||
        !same_page_baseline(page_owner->current_page_baseline(), baseline) ||
        baseline.revision != request.authority.store_revision ||
        (baseline.compatibility_identity_available && baseline.compatibility_identity != request.authority.store_identity) ||
        !candidate.ready() ||
        (projected_store == nullptr && (!page_owner->page_authority_active() ||
            !baseline.page_authority || !baseline.receipt || !candidate.page_native() ||
            !candidate.page_baseline_matches(baseline))) ||
        candidate.volume_id() != request.key.volume_id || candidate.mesh_hash() != request.key.mesh_hash ||
        candidate.revision() != request.authority.store_revision || candidate.store_identity() != request.authority.store_identity) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report; return report.status;
    }
    const auto current_page_value = page_owner->current();
    if (projected_store != nullptr &&
        (!current_page_value || !current_page_value->valid() || !current_page_value->page_backed() ||
         page_owner->page_authority_circuit_broken() ||
         !((baseline.page_authority && page_owner->page_authority_active()) ||
           retained_origin_kind(*current_page_value, baseline)) ||
         !projected_store->initialized || projected_store->facet_count != baseline.root_count ||
         projected_store->store.revision() != baseline.revision ||
         projected_store->store.identity() != request.authority.store_identity ||
         projected_store->store.hierarchy().default_state() != baseline.default_state ||
         !((baseline.receipt == nullptr &&
            projected_store->store.hierarchy().explicit_node_count() == 0u) ||
           (current_page_value->matches(baseline.revision, baseline.semantic_identity) &&
            current_page_value->cpu_hierarchy_owner() == projected_store->store.hierarchy_shared()) ||
           (projection_witness != nullptr && projection_witness->matches(
                baseline.receipt, baseline.revision, projected_store->store))))) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report; return report.status;
    }
    GpuPaintHierarchyCompatibilityHistoryReceipt prepared_receipt;
    if (!gpu_paint_capture_hierarchy_compatibility_history_receipt(candidate, prepared_receipt)) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report; return report.status;
    }
    GpuPaintAuthorityCompatibilityReceipt expected_receipt;
    expected_receipt.source_revision = prepared_receipt.revision;
    expected_receipt.store_identity = prepared_receipt.store_identity;
    expected_receipt.annotation_token = prepared_receipt.annotation_token;
    expected_receipt.barrier = prepared_receipt.barrier;
    expected_receipt.source_topology_hash = prepared_receipt.topology_hash;
    expected_receipt.topology = prepared_receipt.topology;
    expected_receipt.canonical_topology = prepared_receipt.canonical_topology;
    expected_receipt.composed_projection = prepared_receipt.composed_projection;
    if (!valid_compatibility_receipt(request.key, baseline.root_count, expected_receipt)) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report; return report.status;
    }
    if (request.key.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report; return report.status;
    }
    const auto found = m_volume_owners.find(request.key.volume_id);
    if (found != m_volume_owners.end() && (found->second.object_id != request.key.object_id ||
            found->second.mesh_hash != request.key.mesh_hash)) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report; return report.status;
    }
    try {
        SurfacePaintAuthorityObligationRegistry candidate_registry = m_registry;
        std::map<uint64_t, VolumeOwner> candidate_owners = m_volume_owners;
        VolumeOwner& owner = candidate_owners[request.key.volume_id];

        // A Store publication may complete before the Page-native producer is
        // handed off.  Allow a private Store-to-Page reseed only when the
        // previous Published receipt is exact and the sealed candidates carry
        // the same annotation value.  Their barriers may differ because the
        // Store and Page materializers have different proof plans.
        bool reseeded_published = false;
        SurfacePaintAuthorityObligationRecord previous_record;
        const bool previous_claim_matches =
            candidate_registry.query(request.key.volume_id, previous_record) ==
                SurfacePaintAuthorityObligationStatus::Ready &&
            previous_record.route == SurfacePaintAuthorityRoute::Published &&
            previous_record.mesh_hash == request.authority.mesh_hash &&
            previous_record.store_revision == request.authority.store_revision &&
            previous_record.store_identity == request.authority.store_identity;
        // A later real topology consumer may strengthen the same import-origin
        // publication. This is a private reseed with an independently sealed
        // full candidate, never a conversion of the lightweight receipt kind.
        // Final annotation publication still checks the candidate's captured
        // Model epoch; this claim does not mutate Model or the live Registry.
        if (previous_claim_matches && projected_store && current_page_value &&
            current_page_value->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
            retained_origin_kind(*current_page_value, baseline) && !baseline.page_authority &&
            baseline.receipt && baseline.receipt->provenance() ==
                GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection &&
            current_page_value->cpu_hierarchy_owner() == projected_store->store.hierarchy_shared() &&
            baseline.receipt->store_receipt().hierarchy_shared() == projected_store->store.hierarchy_shared() &&
            previous_record.barrier.barrier_version == kSurfacePaintExactImportBarrierVersion &&
            previous_record.annotation_token == current_annotation_token &&
            current_annotation_token == expected_receipt.annotation_token) {
            GpuPaintAuthorityCompatibilityReceipt import_receipt;
            import_receipt.proof_kind = GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin;
            import_receipt.source_revision = previous_record.store_revision;
            import_receipt.store_identity = previous_record.store_identity;
            import_receipt.annotation_token = previous_record.annotation_token;
            import_receipt.barrier = previous_record.barrier;
            const bool exact_store_origin = owner.canonical_store && owner.canonical_store->initialized &&
                !owner.canonical_page_owner && owner.canonical_store->facet_count == baseline.root_count &&
                owner.canonical_store->store.revision() == previous_record.store_revision &&
                owner.canonical_store->store.identity() == previous_record.store_identity &&
                owner.canonical_store->store.hierarchy_shared() == current_page_value->cpu_hierarchy_owner();
            const bool exact_page_origin = !owner.canonical_store && owner.canonical_page_owner == page_owner &&
                same_weak_owner(owner.canonical_page_owner, page_owner) && owner.canonical_page_proof.origin_checkpoint &&
                canonical_page_matches(owner, previous_record.store_revision, previous_record.store_identity) &&
                compatibility_history_aligned(owner) && owner.compatibility_history.front() &&
                compatibility_receipts_equal(*owner.compatibility_history.front(), import_receipt);
            if ((exact_store_origin || exact_page_origin) &&
                gpu_paint_exact_import_origin_receipt_valid(request.key, baseline.root_count, import_receipt)) {
                SurfacePaintAuthorityPublication imported;
                imported.claim = request.authority; imported.barrier = previous_record.barrier;
                imported.annotation_token = previous_record.annotation_token;
                const auto released = candidate_registry.release_published_for_reseed(imported);
                if (released != SurfacePaintAuthorityObligationStatus::Applied) {
                    map_core_status(released, report); out_report = report; return report.status;
                }
                reseeded_published = true;
            }
        }
        if (!reseeded_published && previous_claim_matches &&
            previous_record.barrier.barrier_version == kSurfacePaintExactImportBarrierVersion) {
            report.core_status = previous_record.annotation_token != current_annotation_token ?
                SurfacePaintAuthorityObligationStatus::AnnotationMismatch :
                SurfacePaintAuthorityObligationStatus::BarrierMismatch;
            report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
            out_report = report; return report.status;
        }
        if (!reseeded_published && previous_claim_matches &&
            (owner.canonical_store || (owner.canonical_page_owner == page_owner &&
                canonical_page_matches(owner, request.authority.store_revision, request.authority.store_identity))) &&
            compatibility_history_aligned(owner) &&
            owner.compatibility_history_cursor < owner.compatibility_history.size() &&
            owner.compatibility_history[owner.compatibility_history_cursor]) {
            const GpuPaintAuthorityCompatibilityReceipt& previous_receipt =
                *owner.compatibility_history[owner.compatibility_history_cursor];
            SurfacePaintCompatibilityBarrierToken previous_barrier;
            const bool previous_receipt_exact =
                previous_receipt.source_revision == previous_record.store_revision &&
                previous_receipt.store_identity == previous_record.store_identity &&
                previous_receipt.annotation_token == previous_record.annotation_token &&
                previous_receipt.annotation_token == expected_receipt.annotation_token &&
                ((owner.canonical_store && rebase_compatibility_receipt(
                    request.key, *owner.canonical_store, previous_receipt,
                    previous_barrier) && previous_barrier == previous_record.barrier) ||
                 (!owner.canonical_store && previous_receipt.barrier == previous_record.barrier &&
                  valid_compatibility_receipt(request.key, baseline.root_count, previous_receipt)));
            if (previous_receipt_exact &&
                previous_record.barrier != expected_receipt.barrier) {
                GpuPaintAuthorityCompatibilityReceipt comparable_receipt =
                    previous_receipt;
                comparable_receipt.barrier = expected_receipt.barrier;
                if (compatibility_receipts_equal(comparable_receipt,
                                                 expected_receipt)) {
                    SurfacePaintAuthorityPublication previous_publication;
                    previous_publication.claim = request.authority;
                    previous_publication.barrier = previous_record.barrier;
                    previous_publication.annotation_token =
                        previous_record.annotation_token;
                    const auto released =
                        candidate_registry.release_published_for_reseed(
                            previous_publication);
                    if (released !=
                        SurfacePaintAuthorityObligationStatus::Applied) {
                        map_core_status(released, report);
                        out_report = report;
                        return report.status;
                    }
                    reseeded_published = true;
                }
            }
        }

        GpuPaintCanonicalPageHistorySnapshot history_snapshot;
        bool guarded_history_claim = false;
        auto core = candidate_registry.claim(request.authority);
        if (core == SurfacePaintAuthorityObligationStatus::RevisionMismatch) {
            // Keep normal claims monotonic. Only a proven history transition
            // may reseed the private Registry before atomic publication.
            bool target_published = false;
            for (const auto& checkpoint : owner.page_checkpoints) {
                const auto checkpoint_value = checkpoint.value.lock();
                const bool source_proof = page_proof_matches(checkpoint.proof, baseline, request.authority.store_identity);
                if ((!checkpoint_value && !source_proof) || checkpoint.receipt.annotation_token != current_annotation_token ||
                    checkpoint.receipt.source_revision != baseline.revision ||
                    checkpoint.receipt.store_identity != request.authority.store_identity ||
                    !valid_compatibility_receipt(request.key, baseline.root_count, checkpoint.receipt))
                    continue;
                if (checkpoint_value != current_page_value && !source_proof) {
                    GpuPaintCanonicalStoreHistoryPreflight target_preflight;
                    GpuPaintCanonicalPageBaseline target_baseline;
                    GpuPaintCanonicalStoreShadowReport target_report;
                    // The owner resolves exact cold-origin replacements under
                    // its epoch/history lock; semantic equality alone cannot.
                    if (page_owner->prepare_page_history_transition_to_value(checkpoint_value,
                            target_preflight, target_baseline, target_report) !=
                            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared ||
                        !target_preflight.armed() || !same_page_baseline(target_baseline, baseline))
                        continue;
                }
                auto comparable = checkpoint.receipt;
                comparable.barrier = expected_receipt.barrier;
                target_published = compatibility_receipts_equal(comparable, expected_receipt);
                if (target_published) break;
            }
            SurfacePaintAuthorityObligationStatus retained_failure = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
            const bool guarded_history = owner.canonical_page_owner == page_owner &&
                retained_published_page_matches(owner, request.key, baseline.root_count, previous_record, &retained_failure) &&
                previous_record.store_revision.mesh_revision == baseline.revision.mesh_revision &&
                previous_record.store_revision.domain_revision == baseline.revision.domain_revision &&
                current_annotation_token != 0u && current_annotation_token == expected_receipt.annotation_token &&
                target_published && page_owner->current() == current_page_value &&
                same_page_baseline(page_owner->current_page_baseline(), baseline);
            const bool retained_deferred = retained_failure == SurfacePaintAuthorityObligationStatus::AllocationFailure ||
                retained_failure == SurfacePaintAuthorityObligationStatus::PendingWork;
            if (!guarded_history && retained_deferred) core = retained_failure;
            if (!guarded_history && !retained_deferred) {
                const auto branch = prepare_page_history_claim(owner, request.key,
                    previous_record, page_owner, current_page_value, baseline,
                    current_annotation_token, history_snapshot);
                guarded_history_claim = branch == SurfacePaintAuthorityObligationStatus::Applied;
                if (branch == SurfacePaintAuthorityObligationStatus::AllocationFailure ||
                    branch == SurfacePaintAuthorityObligationStatus::PendingWork)
                    core = branch;
            }
            if (guarded_history || guarded_history_claim) {
                SurfacePaintAuthorityPublication expected_old;
                expected_old.claim.volume_id = request.key.volume_id;
                expected_old.claim.mesh_hash = request.key.mesh_hash;
                expected_old.claim.store_revision = previous_record.store_revision;
                expected_old.claim.store_identity = previous_record.store_identity;
                expected_old.barrier = previous_record.barrier;
                expected_old.annotation_token = previous_record.annotation_token;
                core = candidate_registry.release_published_for_reseed(expected_old);
                if (core == SurfacePaintAuthorityObligationStatus::Applied)
                    core = candidate_registry.claim(request.authority);
            }
        }
        const auto status = map_core_status(core, report);
        if (status != GpuPaintAuthorityProjectStatus::Applied && status != GpuPaintAuthorityProjectStatus::NoChange) {
            out_report = report; return status;
        }
        if (reseeded_published && status != GpuPaintAuthorityProjectStatus::Applied) {
            report.core_status = SurfacePaintAuthorityObligationStatus::BarrierMismatch;
            report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
            out_report = report;
            return report.status;
        }
        const auto page_value = page_owner->current();
        const bool retain_receipt = !reseeded_published && owner.canonical_page_owner == page_owner &&
            (owner.canonical_page_value.lock() == page_value ||
             page_proof_matches(owner.canonical_page_proof, baseline, request.authority.store_identity)) &&
            owner.canonical_page_identity == request.authority.store_identity && compatibility_history_aligned(owner);
        owner.object_id = request.key.object_id; owner.mesh_hash = request.key.mesh_hash;
        // Import publications intentionally have no model-sized topology receipt.
        // Carry their exact version-2 seal only from the real Published Store,
        // bound to the official retained StoreProjection and immutable hierarchy.
        if (owner.canonical_store && owner.canonical_store->initialized &&
            compatibility_history_aligned(owner)) {
            const auto& old_store = *owner.canonical_store;
            SurfacePaintAuthorityObligationRecord old_record;
            GpuPaintAuthorityCompatibilityReceipt origin_receipt;
            bool origin_published = false;
            if (m_registry.query(request.key.volume_id, old_record) == SurfacePaintAuthorityObligationStatus::Ready &&
                old_record.route == SurfacePaintAuthorityRoute::Published &&
                old_record.mesh_hash == request.key.mesh_hash && old_store.facet_count == baseline.root_count &&
                old_record.store_revision == old_store.store.revision() &&
                old_record.store_identity == old_store.store.identity()) {
                if (owner.compatibility_history_cursor < owner.compatibility_history.size() &&
                    owner.compatibility_history[owner.compatibility_history_cursor]) {
                    const auto& old_receipt = *owner.compatibility_history[owner.compatibility_history_cursor];
                    SurfacePaintCompatibilityBarrierToken old_barrier;
                    origin_published = old_record.annotation_token == old_receipt.annotation_token &&
                        rebase_compatibility_receipt(request.key, old_store, old_receipt, old_barrier) &&
                        old_barrier == old_record.barrier;
                    if (origin_published) origin_receipt = old_receipt;
                } else if (old_record.barrier.barrier_version == kSurfacePaintExactImportBarrierVersion) {
                    origin_receipt.proof_kind = GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin;
                    origin_receipt.source_revision = old_record.store_revision;
                    origin_receipt.store_identity = old_record.store_identity;
                    origin_receipt.annotation_token = old_record.annotation_token;
                    origin_receipt.barrier = old_record.barrier;
                    origin_published = gpu_paint_exact_import_origin_receipt_valid(
                        request.key, old_store.facet_count, origin_receipt);
                }
                // Descendants share the exact immutable source even after the
                // imported Page is gone. Keep only an annotation credential,
                // never a synthetic Page checkpoint or a history entry.
                const auto& source = baseline.canonical_source;
                if (origin_published && source && old_record.annotation_token == current_annotation_token &&
                    old_record.store_revision.mesh_revision == baseline.revision.mesh_revision &&
                    old_record.store_revision.domain_revision == baseline.revision.domain_revision &&
                    old_record.store_revision.commit_revision < baseline.revision.commit_revision &&
                    source->default_state() == old_store.store.hierarchy().default_state()) {
                    const auto& seed = source->receipt();
                    const bool exact_seed = seed.valid() && seed.identity() == old_record.store_identity &&
                        seed.hierarchy_shared() == old_store.store.hierarchy_shared() &&
                        same_weak_owner(seed.hierarchy_shared(), old_store.store.hierarchy_shared());
                    const bool implicit_seed = !seed.valid() &&
                        origin_receipt.proof_kind == GpuPaintAuthorityCompatibilityProofKind::FullTopology &&
                        !old_store.store.hierarchy().explicit_node_count() &&
                        source->matches_implicit_default(baseline.root_count, baseline.default_state,
                                                         source->page_semantic_identity());
                    if (exact_seed || implicit_seed) {
                        origin_receipt.source_revision = old_record.store_revision;
                        origin_receipt.barrier = old_record.barrier;
                        owner.source_annotation = std::make_shared<const VolumeOwner::SourceAnnotation>(
                            VolumeOwner::SourceAnnotation{source, origin_receipt});
                    }
                }
                const auto origin = origin_published ?
                    page_owner->retained_page_value_with_compatibility_identity(old_record.store_identity) : nullptr;
                const auto origin_baseline = origin ? origin->page_baseline() : GpuPaintCanonicalPageBaseline{};
                const bool store_projection_origin = origin &&
                    origin->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
                    origin_baseline.compatibility_identity_available &&
                    origin_baseline.compatibility_identity == old_record.store_identity &&
                    origin->cpu_hierarchy_owner() == old_store.store.hierarchy_shared() &&
                    origin_baseline.receipt && origin_baseline.receipt->store_receipt().hierarchy_shared() ==
                        old_store.store.hierarchy_shared();
                // The pre-existing full-topology contract also admits the
                // official empty-Store implicit origin. It has no receipt/CPU
                // backing; the retained-owner query above proved its exact empty
                // structural identity. Import-only seals still require the
                // shared StoreProjection backing and cannot use this branch.
                const bool full_implicit_origin = origin &&
                    origin_receipt.proof_kind == GpuPaintAuthorityCompatibilityProofKind::FullTopology &&
                    origin->kind() == GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage &&
                    !origin_baseline.receipt && !origin->cpu_backed() &&
                    !origin_baseline.compatibility_identity_available &&
                    old_store.store.hierarchy().explicit_node_count() == 0u;
                if (origin && retained_origin_kind(*origin, origin_baseline) && !origin_baseline.page_authority &&
                    origin_baseline.root_count == old_store.facet_count &&
                    origin_baseline.revision == old_record.store_revision &&
                    origin_baseline.default_state == old_store.store.hierarchy().default_state() &&
                    (store_projection_origin || full_implicit_origin)) {
                    origin_receipt.source_revision = old_record.store_revision;
                    origin_receipt.barrier = old_record.barrier;
                    VolumeOwner::PageProof proof;
                    proof.origin_checkpoint = true; proof.version = origin_baseline.version;
                    proof.root_count = origin_baseline.root_count; proof.revision = origin_baseline.revision;
                    proof.semantic_identity = origin_baseline.semantic_identity;
                    proof.default_state = origin_baseline.default_state; proof.archive = origin_baseline.archive;
                    proof.canonical_source = origin_baseline.canonical_source;
                    proof.semantic_tree = baseline_semantic_tree(origin_baseline);
                    owner.page_checkpoints.clear();
                    owner.page_checkpoints.push_back({origin, std::move(origin_receipt), true, std::move(proof)});
                }
            }
        } else if (owner.canonical_page_owner == page_owner && same_weak_owner(owner.canonical_page_owner, page_owner) &&
                   previous_record.route == SurfacePaintAuthorityRoute::Published &&
                   previous_record.annotation_token == current_annotation_token &&
                   previous_record.mesh_hash == request.key.mesh_hash &&
                   previous_record.store_identity == owner.canonical_page_identity &&
                   compatibility_history_aligned(owner) && owner.compatibility_history.front()) {
            // After a second long run of strokes the Model predecessor can be
            // a previous save, not the import. Advance the one annotation seal
            // only when that publication predates the entire history window.
            const auto& previous = *owner.compatibility_history.front();
            const auto& revision = previous.source_revision;
            const auto& proof = owner.canonical_page_proof;
            if (baseline.canonical_source && same_weak_owner(proof.canonical_source, baseline.canonical_source) &&
                proof.revision == revision && proof.root_count == baseline.root_count &&
                proof.default_state == baseline.default_state && proof.version == baseline.version &&
                revision == previous_record.store_revision && revision.mesh_revision == baseline.revision.mesh_revision &&
                revision.domain_revision == baseline.revision.domain_revision &&
                revision.commit_revision < baseline.revision.commit_revision &&
                baseline.revision.commit_revision - revision.commit_revision > page_owner->history_horizon() &&
                previous.store_identity == previous_record.store_identity && previous.barrier == previous_record.barrier &&
                previous.annotation_token == current_annotation_token &&
                valid_compatibility_receipt(request.key, baseline.root_count, previous))
                owner.source_annotation = std::make_shared<const VolumeOwner::SourceAnnotation>(
                    VolumeOwner::SourceAnnotation{baseline.canonical_source, previous});
        }
        owner.canonical_store.reset();
        if (owner.canonical_page_owner && owner.canonical_page_owner != page_owner) {
            owner.page_checkpoints.clear();
            owner.source_annotation.reset();
        }
        owner.canonical_page_owner = std::move(page_owner);
        owner.canonical_page_value = page_value;
        owner.canonical_page_identity = request.authority.store_identity;
        owner.canonical_page_proof.origin_checkpoint = !baseline.page_authority;
        owner.canonical_page_proof.version = baseline.version;
        owner.canonical_page_proof.root_count = baseline.root_count;
        owner.canonical_page_proof.revision = baseline.revision;
        owner.canonical_page_proof.semantic_identity = baseline.semantic_identity;
        owner.canonical_page_proof.default_state = baseline.default_state;
        owner.canonical_page_proof.archive = baseline.archive;
        owner.canonical_page_proof.canonical_source = baseline.canonical_source;
        owner.canonical_page_proof.semantic_tree = baseline_semantic_tree(baseline);
        if (!retain_receipt) {
            // Retain the sealed candidate's expected publication even while the
            // core record remains pending. Public receipt access still requires
            // Published; publish() compares this slot before committing anything.
            owner.compatibility_history.assign(1u, expected_receipt);
            owner.compatibility_history_cursor = 0u;
        } else if (!owner.compatibility_history.front()) {
            owner.compatibility_history.front() = expected_receipt;
        }

        if (guarded_history_claim && !owner.canonical_page_owner->page_history_snapshot_is_current(history_snapshot)) {
            map_core_status(SurfacePaintAuthorityObligationStatus::PendingWork, report);
            out_report = report; return report.status;
        }
        m_registry.swap(candidate_registry); m_volume_owners.swap(candidate_owners);
        out_report = report; return status;
    } catch (const std::bad_alloc&) {
        report.core_status = SurfacePaintAuthorityObligationStatus::AllocationFailure;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report; return report.status;
    }
}

GpuPaintAuthorityProjectStatus GpuPaintAuthorityProjectRegistry::publish(
    const GpuPaintAuthorityProjectPublication& request,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = request.key.project_identity;
    report.first_failed_object_id = request.key.object_id;
    report.first_failed_volume_id = request.key.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (!valid_key(request.key) ||
        !key_matches_claim(request.key, request.authority.claim)) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (request.key.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    const auto found = m_volume_owners.find(request.key.volume_id);
    if (found == m_volume_owners.end() ||
        found->second.object_id != request.key.object_id ||
        found->second.mesh_hash != request.key.mesh_hash) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }

    if (found->second.canonical_page_owner && (!request.compatibility_receipt ||
            !canonical_page_matches(found->second, request.authority.claim.store_revision,
                request.authority.claim.store_identity))) {
        report.core_status = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report; return report.status;
    }
    if (!request.compatibility_receipt.has_value()) {
        // Claim-only and legacy rollout paths carry no reusable topology proof.
        // Preserve their existing core-only behavior; an empty timeline slot
        // intentionally forces detached materialization on future History use.
        const GpuPaintAuthorityProjectStatus status = map_core_status(
            m_registry.publish(request.authority), report);
        if (status == GpuPaintAuthorityProjectStatus::Applied ||
            status == GpuPaintAuthorityProjectStatus::NoChange) {
            report.published_barrier = request.authority.barrier;
            report.published_annotation_token =
                request.authority.annotation_token;
        }
        out_report = report;
        return status;
    }

    const GpuPaintAuthorityCompatibilityReceipt& receipt =
        *request.compatibility_receipt;
    const bool exact_page = canonical_page_matches(found->second,
        request.authority.claim.store_revision, request.authority.claim.store_identity);
    const bool exact_store = found->second.canonical_store && found->second.canonical_store->initialized &&
        found->second.canonical_store->store.revision() == request.authority.claim.store_revision &&
        found->second.canonical_store->store.identity() == request.authority.claim.store_identity;
    const uint32_t facet_count = exact_page ? found->second.canonical_page_owner->current_page_baseline().root_count :
        exact_store ? found->second.canonical_store->facet_count : 0u;
    // Public compatibility publication always carries real full topology.
    // ExactImportOrigin is captured privately from an existing import seal.
    if (receipt.proof_kind != GpuPaintAuthorityCompatibilityProofKind::FullTopology ||
        (!exact_store && !exact_page) ||
        receipt.source_revision != request.authority.claim.store_revision ||
        receipt.store_identity != request.authority.claim.store_identity ||
        receipt.annotation_token != request.authority.annotation_token ||
        receipt.barrier != request.authority.barrier ||
        !valid_compatibility_receipt(
            request.key, facet_count, receipt)) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::BarrierMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    try {
        SurfacePaintAuthorityObligationRegistry candidate_registry =
            m_registry;
        std::map<uint64_t, VolumeOwner> candidate_owners = m_volume_owners;
        const SurfacePaintAuthorityObligationStatus core =
            candidate_registry.publish(request.authority);
        const GpuPaintAuthorityProjectStatus status =
            map_core_status(core, report);
        if (status != GpuPaintAuthorityProjectStatus::Applied &&
            status != GpuPaintAuthorityProjectStatus::NoChange) {
            out_report = report;
            return status;
        }

        VolumeOwner& candidate_owner =
            candidate_owners.find(request.key.volume_id)->second;
        if (!compatibility_history_aligned(candidate_owner)) {
            if (candidate_owner.canonical_page_owner) {
                candidate_owner.compatibility_history.assign(1u, std::nullopt);
                candidate_owner.compatibility_history_cursor = 0u;
            } else {
                reset_compatibility_history(candidate_owner, *candidate_owner.canonical_store);
            }
        }
        const size_t cursor = candidate_owner.compatibility_history_cursor;
        if (cursor >= candidate_owner.compatibility_history.size()) {
            report.core_status =
                SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
            report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
            out_report = report;
            return report.status;
        }
        std::optional<GpuPaintAuthorityCompatibilityReceipt>& slot =
            candidate_owner.compatibility_history[cursor];
        if (slot.has_value() &&
            !compatibility_receipts_equal(*slot, receipt)) {
            report.core_status =
                SurfacePaintAuthorityObligationStatus::BarrierMismatch;
            report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
            out_report = report;
            return report.status;
        }
        if (!slot.has_value())
            slot = receipt;
        remember_page_checkpoint(candidate_owner, receipt);

        m_registry.swap(candidate_registry);
        m_volume_owners.swap(candidate_owners);
        report.published_barrier = request.authority.barrier;
        report.published_annotation_token =
            request.authority.annotation_token;
        out_report = report;
        return status;
    } catch (const std::bad_alloc&) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::AllocationFailure;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::compatibility_history_receipt(
    const GpuPaintAuthorityModelVolumeKey& current,
    GpuPaintAuthorityCompatibilityHistoryPosition position,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt,
    GpuPaintAuthorityProjectReport& out_report) const
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = current.project_identity;
    report.first_failed_object_id = current.object_id;
    report.first_failed_volume_id = current.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (!valid_key(current)) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (current.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    const auto found = m_volume_owners.find(current.volume_id);
    if (found == m_volume_owners.end() ||
        found->second.object_id != current.object_id ||
        found->second.mesh_hash != current.mesh_hash) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }

    SurfacePaintAuthorityObligationRecord record;
    const SurfacePaintAuthorityObligationStatus query_status =
        m_registry.query(current.volume_id, record);
    const VolumeOwner& owner = found->second;
    if (owner.canonical_page_owner) {
        if (query_status != SurfacePaintAuthorityObligationStatus::Ready ||
            record.route != SurfacePaintAuthorityRoute::Published ||
            !canonical_page_matches(owner, record.store_revision, record.store_identity) ||
            !compatibility_history_aligned(owner) || !owner.compatibility_history.front()) {
            report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
            report.core_status = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
            out_report = report; return report.status;
        }
        if (position != GpuPaintAuthorityCompatibilityHistoryPosition::Current) {
            const bool adjacent = position == GpuPaintAuthorityCompatibilityHistoryPosition::Undo ||
                position == GpuPaintAuthorityCompatibilityHistoryPosition::Redo;
            report.status = adjacent ? GpuPaintAuthorityProjectStatus::NotApplicable : GpuPaintAuthorityProjectStatus::InvalidInput;
            report.core_status = adjacent ? SurfacePaintAuthorityObligationStatus::NotApplicable :
                SurfacePaintAuthorityObligationStatus::InvalidInput;
            out_report = report; return report.status;
        }
        const auto& receipt = *owner.compatibility_history.front();
        if (receipt.source_revision != record.store_revision || receipt.store_identity != record.store_identity ||
            receipt.barrier != record.barrier || receipt.annotation_token != record.annotation_token ||
            !valid_compatibility_receipt(current, owner.canonical_page_owner->current_page_baseline().root_count, receipt)) {
            report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
            report.core_status = SurfacePaintAuthorityObligationStatus::BarrierMismatch;
            out_report = report; return report.status;
        }
        if (receipt.proof_kind != GpuPaintAuthorityCompatibilityProofKind::FullTopology) {
            report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
            report.core_status = SurfacePaintAuthorityObligationStatus::NotApplicable;
            out_report = report; return report.status;
        }
        out_receipt = receipt;
        report.status = GpuPaintAuthorityProjectStatus::Ready;
        report.core_status = SurfacePaintAuthorityObligationStatus::Ready;
        report.published_barrier = record.barrier; report.published_annotation_token = record.annotation_token;
        out_report = report; return report.status;
    }
    if (query_status != SurfacePaintAuthorityObligationStatus::Ready ||
        record.route != SurfacePaintAuthorityRoute::Published ||
        !owner.canonical_store.has_value() ||
        !compatibility_history_aligned(owner) ||
        owner.canonical_store->store.revision() != record.store_revision ||
        owner.canonical_store->store.identity() != record.store_identity) {
        report.core_status = query_status ==
                SurfacePaintAuthorityObligationStatus::Ready ?
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch :
            query_status;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    const size_t cursor = owner.compatibility_history_cursor;
    if (cursor >= owner.compatibility_history.size() ||
        !owner.compatibility_history[cursor].has_value()) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    const GpuPaintAuthorityCompatibilityReceipt& current_receipt =
        *owner.compatibility_history[cursor];
    SurfacePaintCompatibilityBarrierToken current_barrier;
    if (current_receipt.store_identity != record.store_identity ||
        current_receipt.annotation_token != record.annotation_token ||
        !rebase_compatibility_receipt(
            current, *owner.canonical_store, current_receipt,
            current_barrier) ||
        current_barrier != record.barrier) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::BarrierMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    size_t requested_index = cursor;
    switch (position) {
    case GpuPaintAuthorityCompatibilityHistoryPosition::Current:
        break;
    case GpuPaintAuthorityCompatibilityHistoryPosition::Undo:
        if (cursor == 0u) {
            report.core_status =
                SurfacePaintAuthorityObligationStatus::NotApplicable;
            report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
            out_report = report;
            return report.status;
        }
        requested_index = cursor - 1u;
        break;
    case GpuPaintAuthorityCompatibilityHistoryPosition::Redo:
        if (cursor + 1u >= owner.compatibility_history.size()) {
            report.core_status =
                SurfacePaintAuthorityObligationStatus::NotApplicable;
            report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
            out_report = report;
            return report.status;
        }
        requested_index = cursor + 1u;
        break;
    default:
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }

    if (!owner.compatibility_history[requested_index].has_value()) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    const GpuPaintAuthorityCompatibilityReceipt& receipt =
        *owner.compatibility_history[requested_index];
    if (receipt.proof_kind != GpuPaintAuthorityCompatibilityProofKind::FullTopology ||
        !valid_compatibility_receipt(
            current, owner.canonical_store->facet_count, receipt)) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::BarrierMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    out_receipt = receipt;
    report.core_status = SurfacePaintAuthorityObligationStatus::Ready;
    report.status = GpuPaintAuthorityProjectStatus::Ready;
    report.published_barrier = record.barrier;
    report.published_annotation_token = record.annotation_token;
    out_report = report;
    return report.status;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::find_compatibility_history_receipt(
    const GpuPaintAuthorityModelVolumeKey& current,
    const SurfacePaintSparseStructuralIdentity& target_identity,
    uint64_t annotation_token,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt,
    size_t& out_history_index,
    GpuPaintAuthorityProjectReport& out_report) const
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = current.project_identity;
    report.first_failed_object_id = current.object_id;
    report.first_failed_volume_id = current.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (!valid_key(current) ||
        target_identity.identity_version !=
            kSurfacePaintSparseStructuralHashVersion ||
        target_identity.visible_hash == 0u) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (current.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    const auto found = m_volume_owners.find(current.volume_id);
    if (found == m_volume_owners.end() ||
        found->second.object_id != current.object_id ||
        found->second.mesh_hash != current.mesh_hash) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }

    SurfacePaintAuthorityObligationRecord record;
    const SurfacePaintAuthorityObligationStatus query_status =
        m_registry.query(current.volume_id, record);
    const VolumeOwner& owner = found->second;
    if (query_status != SurfacePaintAuthorityObligationStatus::Ready ||
        record.route != SurfacePaintAuthorityRoute::Published ||
        !owner.canonical_store.has_value() ||
        !compatibility_history_aligned(owner) ||
        owner.canonical_store->store.revision() != record.store_revision ||
        owner.canonical_store->store.identity() != record.store_identity) {
        report.core_status = query_status ==
                SurfacePaintAuthorityObligationStatus::Ready ?
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch :
            query_status;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    const size_t cursor = owner.compatibility_history_cursor;
    if (cursor >= owner.compatibility_history.size() ||
        !owner.compatibility_history[cursor].has_value()) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    const GpuPaintAuthorityCompatibilityReceipt& current_receipt =
        *owner.compatibility_history[cursor];
    SurfacePaintCompatibilityBarrierToken current_barrier;
    if (current_receipt.store_identity != record.store_identity ||
        current_receipt.annotation_token != record.annotation_token ||
        !rebase_compatibility_receipt(
            current, *owner.canonical_store, current_receipt,
            current_barrier) ||
        current_barrier != record.barrier) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::BarrierMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    size_t match_index = std::numeric_limits<size_t>::max();
    for (size_t index = 0u; index < owner.compatibility_history.size();
         ++index) {
        const auto& slot = owner.compatibility_history[index];
        if (!slot.has_value())
            continue;
        if (slot->proof_kind != GpuPaintAuthorityCompatibilityProofKind::FullTopology ||
            !valid_compatibility_receipt(
                current, owner.canonical_store->facet_count, *slot)) {
            report.core_status =
                SurfacePaintAuthorityObligationStatus::BarrierMismatch;
            report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
            out_report = report;
            return report.status;
        }
        if (slot->store_identity != target_identity ||
            (annotation_token != 0u &&
             slot->annotation_token != annotation_token))
            continue;
        if (match_index != std::numeric_limits<size_t>::max()) {
            // Returning an arbitrary repeated state would let callers move the
            // structural cursor by the wrong number of transactions.
            report.core_status =
                SurfacePaintAuthorityObligationStatus::InvalidInput;
            report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
            out_report = report;
            return report.status;
        }
        match_index = index;
    }

    if (match_index == std::numeric_limits<size_t>::max()) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    out_receipt = *owner.compatibility_history[match_index];
    out_history_index = match_index;
    report.core_status = SurfacePaintAuthorityObligationStatus::Ready;
    report.status = GpuPaintAuthorityProjectStatus::Ready;
    report.published_barrier = record.barrier;
    report.published_annotation_token = record.annotation_token;
    out_report = report;
    return report.status;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::advance_compatibility_history(
    const GpuPaintAuthorityModelVolumeKey& current,
    GpuPaintAuthorityCompatibilityHistoryPosition direction,
    const GpuPaintSparseHierarchyStoreOwner& replayed_store,
    uint64_t loaded_annotation_token,
    GpuPaintAuthorityCompatibilityHistoryReuse& out_reuse,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = current.project_identity;
    report.first_failed_object_id = current.object_id;
    report.first_failed_volume_id = current.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (!valid_key(current) || loaded_annotation_token == 0u ||
        (direction != GpuPaintAuthorityCompatibilityHistoryPosition::Undo &&
         direction != GpuPaintAuthorityCompatibilityHistoryPosition::Redo)) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (current.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    const auto found = m_volume_owners.find(current.volume_id);
    if (found == m_volume_owners.end() ||
        found->second.object_id != current.object_id ||
        found->second.mesh_hash != current.mesh_hash) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }

    SurfacePaintAuthorityObligationRecord record;
    const SurfacePaintAuthorityObligationStatus query_status =
        m_registry.query(current.volume_id, record);
    const VolumeOwner& owner = found->second;
    if (query_status != SurfacePaintAuthorityObligationStatus::Ready ||
        record.route != SurfacePaintAuthorityRoute::Published ||
        !owner.canonical_store.has_value() ||
        !compatibility_history_aligned(owner) ||
        owner.canonical_store->store.revision() != record.store_revision ||
        owner.canonical_store->store.identity() != record.store_identity) {
        report.core_status = query_status ==
                SurfacePaintAuthorityObligationStatus::Ready ?
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch :
            query_status;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    const size_t cursor = owner.compatibility_history_cursor;
    if (cursor >= owner.compatibility_history.size() ||
        !owner.compatibility_history[cursor].has_value()) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    const GpuPaintAuthorityCompatibilityReceipt& current_receipt =
        *owner.compatibility_history[cursor];
    SurfacePaintCompatibilityBarrierToken current_barrier;
    if (current_receipt.store_identity != record.store_identity ||
        current_receipt.annotation_token != record.annotation_token ||
        !rebase_compatibility_receipt(
            current, *owner.canonical_store, current_receipt,
            current_barrier) ||
        current_barrier != record.barrier) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::BarrierMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    size_t target_index = cursor;
    if (direction == GpuPaintAuthorityCompatibilityHistoryPosition::Undo) {
        if (cursor == 0u) {
            report.core_status =
                SurfacePaintAuthorityObligationStatus::NotApplicable;
            report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
            out_report = report;
            return report.status;
        }
        target_index = cursor - 1u;
    } else {
        if (cursor + 1u >= owner.compatibility_history.size()) {
            report.core_status =
                SurfacePaintAuthorityObligationStatus::NotApplicable;
            report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
            out_report = report;
            return report.status;
        }
        target_index = cursor + 1u;
    }
    if (!owner.compatibility_history[target_index].has_value()) {
        // The first inherited Legacy baseline intentionally reaches here. Its
        // exact proof must be materialized asynchronously by the caller.
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    const GpuPaintAuthorityCompatibilityReceipt& target_receipt =
        *owner.compatibility_history[target_index];
    if (target_receipt.proof_kind != GpuPaintAuthorityCompatibilityProofKind::FullTopology ||
        !valid_compatibility_receipt(
            current, owner.canonical_store->facet_count, target_receipt) ||
        target_receipt.annotation_token != loaded_annotation_token) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::AnnotationMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    const GpuPaintSparseHierarchyStoreOwner& previous_store =
        *owner.canonical_store;
    const SurfacePaintRevision& previous_revision =
        previous_store.store.revision();
    const SurfacePaintRevision& replayed_revision =
        replayed_store.store.revision();
    const size_t previous_undo = previous_store.store.undo_depth();
    const size_t previous_redo = previous_store.store.redo_depth();
    const size_t replayed_undo = replayed_store.store.undo_depth();
    const size_t replayed_redo = replayed_store.store.redo_depth();
    const bool revision_advanced_once =
        previous_revision.commit_revision !=
            std::numeric_limits<uint64_t>::max() &&
        replayed_revision.mesh_revision ==
            previous_revision.mesh_revision &&
        replayed_revision.domain_revision ==
            previous_revision.domain_revision &&
        replayed_revision.stroke_id == previous_revision.stroke_id &&
        replayed_revision.commit_revision ==
            previous_revision.commit_revision + 1u;
    const bool depth_advanced_once =
        direction == GpuPaintAuthorityCompatibilityHistoryPosition::Undo ?
            (previous_undo != 0u && replayed_undo + 1u == previous_undo &&
             replayed_redo == previous_redo + 1u) :
            (previous_redo != 0u && replayed_undo == previous_undo + 1u &&
             replayed_redo + 1u == previous_redo);
    if (!replayed_store.initialized ||
        replayed_store.bridge_version != previous_store.bridge_version ||
        replayed_store.facet_count != previous_store.facet_count ||
        replayed_store.store.history_horizon() !=
            previous_store.store.history_horizon() ||
        !revision_advanced_once || !depth_advanced_once ||
        replayed_store.store.identity() != target_receipt.store_identity) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    SurfacePaintCompatibilityBarrierToken rebased_barrier;
    if (!rebase_compatibility_receipt(
            current, replayed_store, target_receipt, rebased_barrier)) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::BarrierMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    try {
        SurfacePaintAuthorityObligationRegistry candidate_registry =
            m_registry;
        std::map<uint64_t, VolumeOwner> candidate_owners = m_volume_owners;

        SurfacePaintAuthorityClaim claim;
        claim.volume_id = current.volume_id;
        claim.mesh_hash = current.mesh_hash;
        claim.store_revision = replayed_revision;
        claim.store_identity = target_receipt.store_identity;
        const SurfacePaintAuthorityObligationStatus claim_core =
            candidate_registry.claim(claim);
        if (claim_core != SurfacePaintAuthorityObligationStatus::Applied &&
            claim_core != SurfacePaintAuthorityObligationStatus::NoChange) {
            map_core_status(claim_core, report);
            out_report = report;
            return report.status;
        }

        SurfacePaintAuthorityPublication publication;
        publication.claim = claim;
        publication.barrier = rebased_barrier;
        publication.annotation_token = loaded_annotation_token;
        const SurfacePaintAuthorityObligationStatus publish_core =
            candidate_registry.publish(publication);
        const GpuPaintAuthorityProjectStatus status =
            map_core_status(publish_core, report);
        if (status != GpuPaintAuthorityProjectStatus::Applied &&
            status != GpuPaintAuthorityProjectStatus::NoChange) {
            out_report = report;
            return status;
        }

        VolumeOwner& candidate_owner =
            candidate_owners.find(current.volume_id)->second;
        candidate_owner.canonical_store.emplace(replayed_store);
        candidate_owner.compatibility_history_cursor = target_index;
        if (!compatibility_history_aligned(candidate_owner)) {
            report.core_status =
                SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
            report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
            out_report = report;
            return report.status;
        }

        GpuPaintAuthorityCompatibilityHistoryReuse reuse;
        reuse.receipt = target_receipt;
        reuse.rebased_barrier = rebased_barrier;
        static_assert(std::is_nothrow_move_assignable<
                          GpuPaintAuthorityCompatibilityHistoryReuse>::value,
                      "History reuse publication must not throw");
        m_registry.swap(candidate_registry);
        m_volume_owners.swap(candidate_owners);
        out_reuse = std::move(reuse);
        report.published_barrier = rebased_barrier;
        report.published_annotation_token = loaded_annotation_token;
        out_report = report;
        return status;
    } catch (const std::bad_alloc&) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::AllocationFailure;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::demote_legacy(
    const GpuPaintAuthorityProjectClaim& expected_current,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = expected_current.key.project_identity;
    report.first_failed_object_id = expected_current.key.object_id;
    report.first_failed_volume_id = expected_current.key.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (!valid_key(expected_current.key) ||
        !key_matches_claim(expected_current.key, expected_current.authority)) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (expected_current.key.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    const auto found = m_volume_owners.find(expected_current.key.volume_id);
    if (found == m_volume_owners.end() ||
        found->second.object_id != expected_current.key.object_id ||
        found->second.mesh_hash != expected_current.key.mesh_hash) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }
    const GpuPaintAuthorityProjectStatus status = map_core_status(
        m_registry.demote_legacy(expected_current.authority), report);
    if (status == GpuPaintAuthorityProjectStatus::Applied ||
        status == GpuPaintAuthorityProjectStatus::NoChange) {
        // Demotion explicitly transfers truth back to Legacy. Destroying the
        // CPU-only Store is no-throw and prevents a later runtime rebuild from
        // resurrecting authority after the obligation route was cleared.
        found->second.canonical_store.reset();
        found->second.canonical_page_owner.reset();
        found->second.source_annotation.reset();
        found->second.page_checkpoints.clear();
        found->second.canonical_page_value.reset();
        found->second.canonical_page_identity = {};
        found->second.canonical_page_proof = {};
        found->second.compatibility_history.clear();
        found->second.compatibility_history_cursor = 0u;
    }
    out_report = report;
    return status;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::remove_volume(
    const GpuPaintAuthorityModelVolumeKey& expected_current,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = expected_current.project_identity;
    report.first_failed_object_id = expected_current.object_id;
    report.first_failed_volume_id = expected_current.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (!valid_key(expected_current)) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (expected_current.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    const auto found = m_volume_owners.find(expected_current.volume_id);
    if (found == m_volume_owners.end() ||
        found->second.object_id != expected_current.object_id ||
        found->second.mesh_hash != expected_current.mesh_hash) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }
    const SurfacePaintAuthorityObligationStatus core =
        m_registry.remove_volume(expected_current.volume_id,
                                 expected_current.mesh_hash);
    const GpuPaintAuthorityProjectStatus status = map_core_status(core, report);
    if (status == GpuPaintAuthorityProjectStatus::Applied) {
        m_volume_owners.erase(found);
        m_legacy_conversions.erase(expected_current.volume_id);
    }
    out_report = report;
    return status;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::reconcile_live_model_keys(
    uint64_t expected_project_identity,
    const std::vector<GpuPaintAuthorityModelVolumeKey>& sorted_live_keys,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = expected_project_identity;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (expected_project_identity == kGpuPaintAuthorityInvalidProjectIdentity ||
        expected_project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }

    uint64_t previous_volume_id = 0u;
    bool have_previous = false;
    for (const GpuPaintAuthorityModelVolumeKey& key : sorted_live_keys) {
        report.first_failed_object_id = key.object_id;
        report.first_failed_volume_id = key.volume_id;
        if (!valid_key(key)) {
            report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
            out_report = report;
            return report.status;
        }
        if (key.project_identity != expected_project_identity) {
            report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
            out_report = report;
            return report.status;
        }
        if (have_previous && key.volume_id <= previous_volume_id) {
            report.core_status =
                SurfacePaintAuthorityObligationStatus::DuplicateVolume;
            report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
            out_report = report;
            return report.status;
        }
        previous_volume_id = key.volume_id;
        have_previous = true;
    }
    report.first_failed_object_id = kGpuPaintAuthorityInvalidObjectId;
    report.first_failed_volume_id = kSurfacePaintAuthorityInvalidVolumeId;

    size_t remove_count = 0u;
    for (const auto& owner_entry : m_volume_owners) {
        const uint64_t volume_id = owner_entry.first;
        const auto live = std::lower_bound(
            sorted_live_keys.begin(), sorted_live_keys.end(), volume_id,
            [](const GpuPaintAuthorityModelVolumeKey& key, uint64_t value) {
                return key.volume_id < value;
            });
        if (live == sorted_live_keys.end() || live->volume_id != volume_id) {
            ++remove_count;
            continue;
        }
        if (live->object_id != owner_entry.second.object_id ||
            live->mesh_hash != owner_entry.second.mesh_hash) {
            report.first_failed_object_id = live->object_id;
            report.first_failed_volume_id = live->volume_id;
            report.core_status = live->mesh_hash != owner_entry.second.mesh_hash ?
                SurfacePaintAuthorityObligationStatus::MeshMismatch :
                SurfacePaintAuthorityObligationStatus::InvalidInput;
            report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
            out_report = report;
            return report.status;
        }
    }

    const auto prune_conversion_owners = [&] {
        for (auto it = m_legacy_conversions.begin(); it != m_legacy_conversions.end();) {
            const auto live = std::lower_bound(sorted_live_keys.begin(), sorted_live_keys.end(), it->first,
                [](const GpuPaintAuthorityModelVolumeKey& key, uint64_t id) { return key.volume_id < id; });
            if (live == sorted_live_keys.end() || live->volume_id != it->first ||
                live->object_id != it->second.boundary.key.object_id || live->mesh_hash != it->second.boundary.key.mesh_hash)
                it = m_legacy_conversions.erase(it);
            else ++it;
        }
    };
    if (remove_count == 0u) {
        prune_conversion_owners();
        report.core_status = SurfacePaintAuthorityObligationStatus::NoChange;
        report.status = GpuPaintAuthorityProjectStatus::NoChange;
        out_report = report;
        return report.status;
    }

    try {
        // Both copies are private. Any removal validation failure affects only
        // candidate_registry. Publish with noexcept swaps after every removal.
        SurfacePaintAuthorityObligationRegistry candidate_registry =
            m_registry;
        std::map<uint64_t, VolumeOwner> candidate_owners = m_volume_owners;
        for (auto owner = candidate_owners.begin();
             owner != candidate_owners.end();) {
            const uint64_t volume_id = owner->first;
            const auto live = std::lower_bound(
                sorted_live_keys.begin(), sorted_live_keys.end(), volume_id,
                [](const GpuPaintAuthorityModelVolumeKey& key,
                   uint64_t value) { return key.volume_id < value; });
            if (live != sorted_live_keys.end() &&
                live->volume_id == volume_id) {
                ++owner;
                continue;
            }
            const SurfacePaintAuthorityObligationStatus core =
                candidate_registry.remove_volume(volume_id,
                                                 owner->second.mesh_hash);
            if (core != SurfacePaintAuthorityObligationStatus::Applied) {
                report.core_status = core;
                report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
                report.first_failed_object_id = owner->second.object_id;
                report.first_failed_volume_id = volume_id;
                out_report = report;
                return report.status;
            }
            owner = candidate_owners.erase(owner);
        }
        m_registry.swap(candidate_registry);
        m_volume_owners.swap(candidate_owners);
        prune_conversion_owners();
        report.core_status = SurfacePaintAuthorityObligationStatus::Applied;
        report.status = GpuPaintAuthorityProjectStatus::Applied;
        out_report = report;
        return report.status;
    } catch (const std::bad_alloc&) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::AllocationFailure;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }
}

SurfacePaintAuthorityObligationStatus
GpuPaintAuthorityProjectRegistry::validate_imported_snapshot_seed(
    const GpuPaintAuthorityModelVolumeKey& current, uint32_t expected_facet_count,
    uint64_t expected_mesh_revision, uint64_t expected_domain_revision,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& seed,
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& value,
    SurfacePaintAuthorityObligationRecord& out_record) const
{
    using Core = SurfacePaintAuthorityObligationStatus;
    if (!valid_key(current) || !expected_facet_count || !expected_mesh_revision || !expected_domain_revision)
        return Core::InvalidInput;
    if (current.project_identity != m_project_identity) return Core::InvalidInput;
    const auto found = m_volume_owners.find(current.volume_id);
    if (found == m_volume_owners.end() || found->second.object_id != current.object_id ||
        found->second.mesh_hash != current.mesh_hash) return Core::StoreIdentityMismatch;
    const auto& owner = found->second;
    SurfacePaintAuthorityObligationRecord record;
    const auto queried = m_registry.query(current.volume_id, record);
    if (queried != Core::Ready) return queried;
    if (record.route != SurfacePaintAuthorityRoute::Published)
        return record.route == SurfacePaintAuthorityRoute::PublicationRequired ? Core::PublicationRequired : Core::InvalidInput;
    if (!owner.canonical_store || owner.canonical_page_owner || !owner.page_checkpoints.empty() ||
        !compatibility_history_aligned(owner) || owner.compatibility_history.size() != 1u ||
        owner.compatibility_history_cursor != 0u || owner.compatibility_history.front())
        return Core::StoreIdentityMismatch;
    const auto& store = *owner.canonical_store;
    if (!store.initialized || store.facet_count != expected_facet_count ||
        store.store.undo_depth() != 0u || store.store.redo_depth() != 0u ||
        store.store.hierarchy().default_state() != SurfacePaintState::Unpainted ||
        store.store.revision() != record.store_revision || store.store.identity() != record.store_identity ||
        record.mesh_hash != current.mesh_hash || record.store_revision.mesh_revision != expected_mesh_revision ||
        record.store_revision.domain_revision != expected_domain_revision)
        return Core::StoreIdentityMismatch;
    GpuPaintAuthorityCompatibilityReceipt imported;
    imported.proof_kind = GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin;
    imported.source_revision = record.store_revision; imported.store_identity = record.store_identity;
    imported.annotation_token = record.annotation_token; imported.barrier = record.barrier;
    if (!gpu_paint_exact_import_origin_receipt_valid(current, expected_facet_count, imported))
        return Core::BarrierMismatch;
    if (!seed || !seed->initialized() || seed->page_authority_active() || seed->page_authority_circuit_broken() ||
        seed->history_size() != 0u || seed->history_cursor() != 0u || !value || seed->current() != value ||
        !value->valid() || value->kind() != GpuPaintCanonicalStoreValueKind::StoreProjection ||
        value->authority_eligible() || !value->cpu_backed() || !value->page_backed())
        return Core::StoreIdentityMismatch;
    const auto baseline = value->page_baseline();
    const auto hierarchy = store.store.hierarchy_shared();
    if (!baseline.valid() || baseline.page_authority || !baseline.cpu_store_fallback_available ||
        !baseline.compatibility_identity_available || baseline.compatibility_identity != record.store_identity ||
        baseline.revision != record.store_revision || baseline.root_count != expected_facet_count ||
        baseline.default_state != store.store.hierarchy().default_state() || !baseline.receipt ||
        baseline.receipt->provenance() != GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection ||
        !baseline.receipt->store_receipt().valid() || baseline.receipt->store_receipt().identity() != record.store_identity ||
        value->cpu_hierarchy_owner() != hierarchy || !same_weak_owner(value->cpu_hierarchy_owner(), hierarchy) ||
        baseline.receipt->store_receipt().hierarchy_shared() != hierarchy ||
        !same_weak_owner(baseline.receipt->store_receipt().hierarchy_shared(), hierarchy))
        return Core::StoreIdentityMismatch;
    out_record = record;
    return Core::Ready;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::capture_imported_snapshot_navigation(
    const GpuPaintAuthorityModelVolumeKey& current, uint32_t expected_facet_count,
    uint64_t expected_mesh_revision, uint64_t expected_domain_revision,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& runtime_seed,
    const GpuPaintApplicationHistoryNavigation& navigation, size_t observed_target,
    uint64_t target_annotation_token, uint64_t target_annotation_epoch,
    std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation>& out_context,
    GpuPaintAuthorityProjectReport& out_report) const
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = current.project_identity; report.first_failed_object_id = current.object_id;
    report.first_failed_volume_id = current.volume_id;
    if (!on_owner_thread()) { report.status = GpuPaintAuthorityProjectStatus::WrongThread; out_report = report; return report.status; }
    const auto finish = [&](SurfacePaintAuthorityObligationStatus core) {
        const auto status = map_core_status(core, report); out_report = report; return status;
    };
    if (!navigation.valid || navigation.crosses_boundary || navigation.source == navigation.target ||
        navigation.target != observed_target || !target_annotation_token || !target_annotation_epoch)
        return finish(SurfacePaintAuthorityObligationStatus::InvalidInput);
    const auto value = runtime_seed ? runtime_seed->current() : nullptr;
    SurfacePaintAuthorityObligationRecord record;
    const auto qualified = validate_imported_snapshot_seed(current, expected_facet_count,
        expected_mesh_revision, expected_domain_revision, runtime_seed, value, record);
    if (qualified != SurfacePaintAuthorityObligationStatus::Ready) return finish(qualified);
    if (target_annotation_token == record.annotation_token)
        return finish(SurfacePaintAuthorityObligationStatus::InvalidInput);
    try {
        auto context = std::make_shared<GpuPaintAuthorityImportedSnapshotNavigation>();
        const auto captured = runtime_seed->capture_page_history_snapshot(value, context->m_seed_snapshot);
        if (captured != GpuPaintCanonicalStoreShadowStatus::HistoryPrepared ||
            context->m_seed_snapshot.cursor() != 0u || context->m_seed_snapshot.values().size() != 1u ||
            context->m_seed_snapshot.values().front() != value)
            return finish(captured == GpuPaintCanonicalStoreShadowStatus::AllocationFailed ?
                SurfacePaintAuthorityObligationStatus::AllocationFailure : SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
        context->m_key = current; context->m_facets = expected_facet_count;
        context->m_source = navigation.source; context->m_target = navigation.target;
        context->m_target_token = target_annotation_token; context->m_target_epoch = target_annotation_epoch;
        context->m_record = record; context->m_seed = runtime_seed; context->m_value = value;
        if (!runtime_seed->page_history_snapshot_is_current(context->m_seed_snapshot))
            return finish(SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
        out_context = std::move(context);
        return finish(SurfacePaintAuthorityObligationStatus::Ready);
    } catch (const std::bad_alloc&) {
        return finish(SurfacePaintAuthorityObligationStatus::AllocationFailure);
    }
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::prepare_imported_snapshot_reseed(
    const GpuPaintAuthorityModelVolumeKey& current, uint32_t expected_facet_count,
    uint64_t expected_mesh_revision, uint64_t expected_domain_revision,
    const std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation>& context,
    size_t observed_target, uint64_t target_annotation_token, uint64_t target_annotation_epoch,
    std::unique_ptr<GpuPaintAuthorityProjectRegistry>& out_registry,
    GpuPaintAuthorityProjectReport& out_report) const
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = current.project_identity; report.first_failed_object_id = current.object_id;
    report.first_failed_volume_id = current.volume_id;
    if (!on_owner_thread()) { report.status = GpuPaintAuthorityProjectStatus::WrongThread; out_report = report; return report.status; }
    const auto finish = [&](SurfacePaintAuthorityObligationStatus core) {
        const auto status = map_core_status(core, report); out_report = report; return status;
    };
    if (!context || context->m_key.bridge_version != current.bridge_version ||
        context->m_key.annotation_target != current.annotation_target || context->m_key.project_identity != current.project_identity ||
        context->m_key.object_id != current.object_id || context->m_key.volume_id != current.volume_id ||
        context->m_key.mesh_hash != current.mesh_hash || context->m_facets != expected_facet_count ||
        context->m_target != observed_target || context->m_target_token != target_annotation_token ||
        context->m_target_epoch != target_annotation_epoch || context->m_source == context->m_target)
        return finish(SurfacePaintAuthorityObligationStatus::InvalidInput);
    SurfacePaintAuthorityObligationRecord record;
    const auto qualified = validate_imported_snapshot_seed(current, expected_facet_count,
        expected_mesh_revision, expected_domain_revision, context->m_seed, context->m_value, record);
    if (qualified != SurfacePaintAuthorityObligationStatus::Ready) return finish(qualified);
    if (record != context->m_record || !context->m_seed->page_history_snapshot_is_current(context->m_seed_snapshot))
        return finish(SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
    try {
        auto candidate = std::make_unique<GpuPaintAuthorityProjectRegistry>(*this);
        GpuPaintAuthorityProjectReport removed;
        const auto status = map_core_status(candidate->m_registry.remove_volume(current.volume_id, current.mesh_hash), removed);
        if (status != GpuPaintAuthorityProjectStatus::Applied) { out_report = removed; return status; }
        candidate->m_volume_owners.erase(current.volume_id);
        // This replaces a derivative of the same mesh, not the Model volume.
        // Compact CPU/conversion history must survive a new imported epoch.
        const auto conversion = candidate->m_legacy_conversions.find(current.volume_id);
        if (conversion != candidate->m_legacy_conversions.end()) {
            conversion->second.transitions.clear();
            conversion->second.predecessors.clear();
        }
        // The only removed value is a proven, unchanged import derivative.
        // Live Registry and source seed remain retained until a complete target
        // import and all GUI derivatives are ready for their existing swap.
        out_registry = std::move(candidate);
        return finish(SurfacePaintAuthorityObligationStatus::Ready);
    } catch (const std::bad_alloc&) {
        return finish(SurfacePaintAuthorityObligationStatus::AllocationFailure);
    }
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::forget_volume(
    uint64_t expected_project_identity,
    uint64_t expected_object_id,
    uint64_t volume_id,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = expected_project_identity;
    report.first_failed_object_id = expected_object_id;
    report.first_failed_volume_id = volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (expected_project_identity == kGpuPaintAuthorityInvalidProjectIdentity ||
        expected_object_id == kGpuPaintAuthorityInvalidObjectId ||
        volume_id == kSurfacePaintAuthorityInvalidVolumeId) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (expected_project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    const auto found = m_volume_owners.find(volume_id);
    if (found == m_volume_owners.end() ||
        found->second.object_id != expected_object_id) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }

    // Core removal validates against the registry's pre-replacement mesh
    // identity, rather than a potentially already-mutated live ModelVolume.
    const SurfacePaintAuthorityObligationStatus core =
        m_registry.remove_volume(volume_id, found->second.mesh_hash);
    const GpuPaintAuthorityProjectStatus status =
        map_core_status(core, report);
    if (status == GpuPaintAuthorityProjectStatus::Applied)
        m_volume_owners.erase(found);
    out_report = report;
    return status;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::release_for_runtime_reseed(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint64_t current_annotation_token,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = current.project_identity;
    report.first_failed_object_id = current.object_id;
    report.first_failed_volume_id = current.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (!valid_key(current) || current_annotation_token == 0u) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (current.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }

    const auto owner = m_volume_owners.find(current.volume_id);
    if (owner == m_volume_owners.end()) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    if (owner->second.object_id != current.object_id ||
        owner->second.mesh_hash != current.mesh_hash) {
        report.core_status = owner->second.mesh_hash != current.mesh_hash ?
            SurfacePaintAuthorityObligationStatus::MeshMismatch :
            SurfacePaintAuthorityObligationStatus::InvalidInput;
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }
    // A canonical Store can be restored exactly and must never be discarded
    // merely because a transient runtime vanished. Even an exactly invertible
    // compatibility annotation does not retain this Store's history/epoch.
    if (owner->second.canonical_store.has_value() || owner->second.canonical_page_owner) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    SurfacePaintAuthorityObligationRecord record;
    const SurfacePaintAuthorityObligationStatus query_status =
        m_registry.query(current.volume_id, record);
    if (query_status != SurfacePaintAuthorityObligationStatus::Ready) {
        report.core_status = query_status;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    SurfacePaintAuthorityObligationStatus core =
        SurfacePaintAuthorityObligationStatus::NotApplicable;
    if (record.route == SurfacePaintAuthorityRoute::Legacy) {
        // Legacy carries no unpublished structural value. Removing the stale
        // epoch record permits a freshly allocated Store to start its own
        // revision chain after Phase1 loss.
        core = m_registry.remove_volume(current.volume_id, current.mesh_hash);
    } else {
        SurfacePaintAuthorityPublication expected;
        expected.claim.volume_id = record.volume_id;
        expected.claim.mesh_hash = record.mesh_hash;
        expected.claim.store_revision = record.store_revision;
        expected.claim.store_identity = record.store_identity;
        expected.barrier = record.barrier;
        expected.annotation_token = current_annotation_token;
        core = m_registry.release_published_for_reseed(expected);
    }

    const GpuPaintAuthorityProjectStatus status =
        map_core_status(core, report);
    if (status == GpuPaintAuthorityProjectStatus::Applied)
        m_volume_owners.erase(owner);
    out_report = report;
    return status;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::restore_canonical_store(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint32_t expected_facet_count,
    uint64_t expected_mesh_revision,
    uint64_t expected_domain_revision,
    uint64_t current_annotation_token,
    GpuPaintSparseHierarchyStoreOwner& out_store,
    GpuPaintAuthorityProjectReport& out_report) const
{
    return restore_canonical_store_impl(
        current, expected_facet_count, expected_mesh_revision,
        expected_domain_revision, current_annotation_token,
        RestoreMode::PublishedExact, out_store, out_report);
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::lease_canonical_store_for_scene_render(
    uint64_t project_identity,
    uint64_t object_id,
    uint64_t volume_id,
    uint32_t expected_facet_count,
    GpuPaintAuthorityModelVolumeKey& out_key,
    GpuPaintSparseHierarchyStoreOwner& out_store,
    GpuPaintAuthorityProjectReport& out_report,
    bool replace_complete_value,
    uint64_t current_annotation_token) const
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = project_identity;
    report.first_failed_object_id = object_id;
    report.first_failed_volume_id = volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (project_identity == kGpuPaintAuthorityInvalidProjectIdentity ||
        object_id == kGpuPaintAuthorityInvalidObjectId ||
        volume_id == kSurfacePaintAuthorityInvalidVolumeId ||
        expected_facet_count == 0u) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }

    const auto found = m_volume_owners.find(volume_id);
    if (found == m_volume_owners.end()) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    if (found->second.object_id != object_id) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }
    if (!found->second.canonical_store.has_value()) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    // The project owner already paid for an exact geometry hash when it
    // claimed/reconciled this volume. Reusing that immutable key is what keeps
    // an ordinary render frame allocation-free with respect to the full mesh.
    // ObjectID/volume ID plus facet count still reject stale GLVolume records;
    // mesh replacement must remove/reconcile the owner before rendering.
    GpuPaintAuthorityModelVolumeKey key;
    key.annotation_target = m_annotation_target;
    key.project_identity = project_identity;
    key.object_id = object_id;
    key.volume_id = volume_id;
    key.mesh_hash = found->second.mesh_hash;
    const SurfacePaintRevision revision =
        found->second.canonical_store->store.revision();

    GpuPaintSparseHierarchyStoreOwner candidate;
    const GpuPaintAuthorityProjectStatus status =
        restore_canonical_store_impl(
            key, expected_facet_count, revision.mesh_revision,
            revision.domain_revision, current_annotation_token,
            replace_complete_value ? RestoreMode::SceneReplacement :
                RestoreMode::SceneRender, candidate, report);
    if (status == GpuPaintAuthorityProjectStatus::Ready) {
        out_key = key;
        out_store = std::move(candidate);
    }
    out_report = report;
    return status;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::lease_canonical_store_for_compatibility_publication(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint32_t expected_facet_count,
    uint64_t expected_mesh_revision,
    uint64_t expected_domain_revision,
    GpuPaintSparseHierarchyStoreOwner& out_store,
    GpuPaintAuthorityProjectReport& out_report) const
{
    return restore_canonical_store_impl(
        current, expected_facet_count, expected_mesh_revision,
        expected_domain_revision, 0u, RestoreMode::CompatibilityPublication,
        out_store, out_report);
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::
restore_canonical_store_for_history_reconcile(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint32_t expected_facet_count,
    uint64_t expected_mesh_revision,
    uint64_t expected_domain_revision,
    uint64_t current_annotation_token,
    GpuPaintSparseHierarchyStoreOwner& out_store,
    GpuPaintAuthorityProjectReport& out_report) const
{
    return restore_canonical_store_impl(
        current, expected_facet_count, expected_mesh_revision,
        expected_domain_revision, current_annotation_token,
        RestoreMode::PublishedHistory, out_store, out_report);
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::
restore_canonical_store_for_pending_publication(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint32_t expected_facet_count,
    uint64_t expected_mesh_revision,
    uint64_t expected_domain_revision,
    GpuPaintSparseHierarchyStoreOwner& out_store,
    GpuPaintAuthorityProjectReport& out_report) const
{
    return restore_canonical_store_impl(
        current, expected_facet_count, expected_mesh_revision,
        expected_domain_revision, 0u, RestoreMode::PendingPublication,
        out_store, out_report);
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::lease_published_page_checkpoint_for_painter(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint32_t expected_facet_count, uint64_t expected_mesh_revision,
    uint64_t expected_domain_revision, uint64_t current_annotation_token,
    std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
    std::shared_ptr<const GpuPaintCanonicalStoreValue>& out_target,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt,
    GpuPaintAuthorityProjectReport& out_report) const
{
    return lease_published_page_checkpoint_impl(current, expected_facet_count,
        expected_mesh_revision, expected_domain_revision, current_annotation_token,
        nullptr, out_owner, out_target, out_receipt, out_report);
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::lease_exact_published_page_checkpoint_for_painter(
    const GpuPaintAuthorityModelVolumeKey& current,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_owner,
    const GpuPaintCanonicalPageBaseline& expected_baseline,
    uint64_t current_annotation_token,
    std::shared_ptr<const GpuPaintCanonicalStoreValue>& out_target,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt,
    GpuPaintAuthorityProjectReport& out_report) const
{
    if (!expected_owner || !expected_baseline.valid()) {
        GpuPaintAuthorityProjectReport report;
        report.project_identity = current.project_identity;
        report.first_failed_object_id = current.object_id;
        report.first_failed_volume_id = current.volume_id;
        report.core_status = SurfacePaintAuthorityObligationStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> target;
    GpuPaintAuthorityCompatibilityReceipt receipt;
    const auto status = lease_published_page_checkpoint_impl(current, expected_baseline.root_count,
        expected_baseline.revision.mesh_revision, expected_baseline.revision.domain_revision,
        current_annotation_token, &expected_baseline, owner, target, receipt, out_report);
    if (status != GpuPaintAuthorityProjectStatus::Ready) return status;
    if (owner != expected_owner || !same_weak_owner(owner, expected_owner)) {
        out_report.core_status = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
    }
    out_target = std::move(target); out_receipt = std::move(receipt);
    return status;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::lease_published_page_predecessor_for_painter(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint32_t expected_facet_count, uint64_t expected_mesh_revision,
    uint64_t expected_domain_revision, uint64_t current_annotation_token,
    std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
    std::shared_ptr<const GpuPaintCanonicalStoreValue>& out_target,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt,
    GpuPaintAuthorityProjectReport& out_report) const
{
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    GpuPaintCanonicalPageBaseline baseline;
    GpuPaintAuthorityCompatibilityReceipt receipt;
    const auto strict = lease_canonical_page_for_painter(current, expected_facet_count,
        expected_mesh_revision, expected_domain_revision, current_annotation_token,
        owner, baseline, receipt, out_report);
    if (strict == GpuPaintAuthorityProjectStatus::Ready) {
        out_target = owner->current(); out_owner = std::move(owner); out_receipt = std::move(receipt);
        return strict;
    }
    if (strict != GpuPaintAuthorityProjectStatus::CoreRejected ||
        (out_report.core_status != SurfacePaintAuthorityObligationStatus::AnnotationMismatch &&
         out_report.core_status != SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch)) return strict;
    const auto found = m_volume_owners.find(current.volume_id);
    SurfacePaintAuthorityObligationRecord record;
    if (found == m_volume_owners.end() ||
        m_registry.query(current.volume_id, record) != SurfacePaintAuthorityObligationStatus::Ready)
        return strict;
    // This is the registered Published source, not a token-based choice among
    // history values. Different Model data continues through the unique lease.
    if (record.annotation_token != current_annotation_token)
        return lease_published_page_checkpoint_for_painter(current, expected_facet_count,
            expected_mesh_revision, expected_domain_revision, current_annotation_token,
            out_owner, out_target, out_receipt, out_report);
    const auto& durable = found->second;
    SurfacePaintAuthorityObligationStatus failure = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
    if (!retained_published_page_matches(durable, current, expected_facet_count, record, &failure)) {
        out_report.core_status = failure;
        return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
    }
    std::shared_ptr<const GpuPaintCanonicalStoreValue> source;
    const auto resolved = resolve_retained_page_proof(durable.canonical_page_owner,
        durable.canonical_page_value, durable.canonical_page_proof, record.store_identity, source);
    if (resolved != SurfacePaintAuthorityObligationStatus::Ready) {
        out_report.core_status = resolved;
        return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
    }
    const auto retained = source ? source->page_baseline() : GpuPaintCanonicalPageBaseline{};
    if (!retained.valid() || retained.root_count != expected_facet_count ||
        retained.revision != record.store_revision ||
        retained.revision.mesh_revision != expected_mesh_revision ||
        retained.revision.domain_revision != expected_domain_revision) {
        out_report.core_status = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
    }
    out_owner = durable.canonical_page_owner; out_target = std::move(source);
    out_receipt = *durable.compatibility_history.front();
    out_report.published_barrier = record.barrier;
    out_report.published_annotation_token = record.annotation_token;
    out_report.core_status = SurfacePaintAuthorityObligationStatus::Ready;
    return out_report.status = GpuPaintAuthorityProjectStatus::Ready;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::lease_published_annotation_for_history(
    const GpuPaintAuthorityModelVolumeKey& current,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_owner,
    const GpuPaintCanonicalPageBaseline& target,
    uint64_t current_annotation_token,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt,
    GpuPaintAuthorityProjectReport& out_report) const
{
    using Core = SurfacePaintAuthorityObligationStatus;
    using Status = GpuPaintAuthorityProjectStatus;
    GpuPaintAuthorityProjectReport report;
    report.project_identity = current.project_identity;
    report.first_failed_object_id = current.object_id;
    report.first_failed_volume_id = current.volume_id;
    const auto finish = [&](Status status, Core core) {
        report.status = status; report.core_status = core; out_report = report;
        return status;
    };
    if (!on_owner_thread()) return finish(Status::WrongThread, Core::InvalidInput);
    if (!valid_key(current) || !expected_owner || !target.valid() || !current_annotation_token)
        return finish(Status::InvalidInput, Core::InvalidInput);
    if (current.project_identity != m_project_identity)
        return finish(Status::ProjectMismatch, Core::InvalidInput);
    const auto found = m_volume_owners.find(current.volume_id);
    if (found == m_volume_owners.end()) return finish(Status::NotApplicable, Core::NotApplicable);
    const auto& owner = found->second;
    if (owner.object_id != current.object_id || owner.mesh_hash != current.mesh_hash)
        return finish(Status::ObjectMismatch, Core::InvalidInput);
    if (owner.canonical_store || owner.canonical_page_owner != expected_owner ||
        !same_weak_owner(owner.canonical_page_owner, expected_owner) ||
        expected_owner->page_authority_circuit_broken())
        return finish(Status::CoreRejected, Core::StoreIdentityMismatch);
    SurfacePaintAuthorityObligationRecord record;
    const auto query = m_registry.query(current.volume_id, record);
    if (query != Core::Ready) return finish(Status::CoreRejected, query);
    if (record.route != SurfacePaintAuthorityRoute::Published)
        return finish(Status::CoreRejected, record.route == SurfacePaintAuthorityRoute::PublicationRequired ?
            Core::PublicationRequired : Core::InvalidInput);
    const auto& proof = owner.canonical_page_proof;
    if (record.mesh_hash != current.mesh_hash || owner.canonical_page_identity != record.store_identity ||
        proof.revision != record.store_revision || proof.root_count != target.root_count ||
        record.store_revision.mesh_revision != target.revision.mesh_revision ||
        record.store_revision.domain_revision != target.revision.domain_revision ||
        !compatibility_history_aligned(owner) || !owner.compatibility_history.front())
        return finish(Status::CoreRejected, Core::StoreIdentityMismatch);
    const auto& receipt = *owner.compatibility_history.front();
    if (receipt.source_revision != record.store_revision || receipt.store_identity != record.store_identity ||
        receipt.barrier != record.barrier || receipt.annotation_token != record.annotation_token ||
        !valid_compatibility_receipt(current, target.root_count, receipt) ||
        (receipt.proof_kind == GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin && !proof.origin_checkpoint))
        return finish(Status::CoreRejected, Core::BarrierMismatch);

    const auto* annotation = &receipt;
    if (record.annotation_token != current_annotation_token) {
        annotation = source_annotation_for_history(owner, current, target, current_annotation_token);
        if (!annotation) return finish(Status::CoreRejected, Core::AnnotationMismatch);
    }

    // Prove the recent target independently; the Published annotation grants no
    // authority to a caller-created or evicted Page, even with matching hashes.
    GpuPaintCanonicalPageHistorySnapshot snapshot;
    const auto captured = expected_owner->capture_page_history_snapshot(expected_owner->current(), snapshot);
    if (captured == GpuPaintCanonicalStoreShadowStatus::AllocationFailed)
        return finish(Status::CoreRejected, Core::AllocationFailure);
    if (captured == GpuPaintCanonicalStoreShadowStatus::Stale)
        return finish(Status::CoreRejected, Core::PendingWork);
    if (captured != GpuPaintCanonicalStoreShadowStatus::HistoryPrepared)
        return finish(Status::CoreRejected, Core::StoreIdentityMismatch);
    bool retained = false;
    for (const auto& value : snapshot.values()) {
        if (!value || !value->page_backed()) continue;
        const auto baseline = value->page_baseline();
        if (same_page_baseline(baseline, target) &&
            baseline.cpu_store_fallback_available == target.cpu_store_fallback_available &&
            same_weak_owner(baseline.receipt, target.receipt) &&
            same_weak_owner(baseline.archive, target.archive) &&
            same_weak_owner(baseline.canonical_source, target.canonical_source)) {
            retained = true;
            break;
        }
    }
    if (!retained) return finish(Status::CoreRejected, Core::StoreIdentityMismatch);
    if (!expected_owner->page_history_snapshot_is_current(snapshot))
        return finish(Status::CoreRejected, Core::PendingWork);
    report.published_barrier = annotation->barrier;
    report.published_annotation_token = annotation->annotation_token;
    out_receipt = *annotation;
    return finish(Status::Ready, Core::Ready);
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::lease_published_page_checkpoint_impl(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint32_t expected_facet_count, uint64_t expected_mesh_revision,
    uint64_t expected_domain_revision, uint64_t current_annotation_token,
    const GpuPaintCanonicalPageBaseline* exact_baseline,
    std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
    std::shared_ptr<const GpuPaintCanonicalStoreValue>& out_target,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt,
    GpuPaintAuthorityProjectReport& out_report) const
{
    const auto exact_matches = [&](const GpuPaintCanonicalPageBaseline& candidate) {
        return !exact_baseline ||
            (same_page_baseline(candidate, *exact_baseline) &&
             candidate.cpu_store_fallback_available == exact_baseline->cpu_store_fallback_available &&
             same_weak_owner(candidate.receipt, exact_baseline->receipt) &&
             same_weak_owner(candidate.archive, exact_baseline->archive) &&
             same_weak_owner(candidate.canonical_source, exact_baseline->canonical_source) &&
             same_weak_owner(baseline_semantic_tree(candidate), baseline_semantic_tree(*exact_baseline)));
    };
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    GpuPaintCanonicalPageBaseline baseline;
    GpuPaintAuthorityCompatibilityReceipt receipt;
    const auto strict = lease_canonical_page_for_painter(current, expected_facet_count,
        expected_mesh_revision, expected_domain_revision, current_annotation_token,
        owner, baseline, receipt, out_report);
    if (strict == GpuPaintAuthorityProjectStatus::Ready && exact_matches(baseline)) {
        out_target = owner->current(); out_owner = std::move(owner); out_receipt = std::move(receipt);
        return strict;
    }
    if (strict != GpuPaintAuthorityProjectStatus::Ready &&
        (strict != GpuPaintAuthorityProjectStatus::CoreRejected ||
        (out_report.core_status != SurfacePaintAuthorityObligationStatus::AnnotationMismatch &&
         out_report.core_status != SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch))) return strict;
    // Native Page commits can precede their compatibility publication. In that
    // case the owner has advanced while Registry still proves a retained old
    // Published value. Only the complete retained Published/source proof below,
    // never this status alone, may recover that actual Model predecessor.
    const auto found = m_volume_owners.find(current.volume_id);
    const VolumeOwner& durable = found->second;
    SurfacePaintAuthorityObligationRecord record;
    SurfacePaintAuthorityObligationStatus retained_failure = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
    if (m_registry.query(current.volume_id, record) != SurfacePaintAuthorityObligationStatus::Ready ||
        !retained_published_page_matches(durable, current, expected_facet_count, record, &retained_failure)) {
        out_report.core_status = retained_failure;
        return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
    }
    std::shared_ptr<const GpuPaintCanonicalStoreValue> target;
    for (const auto& checkpoint : durable.page_checkpoints) {
        if (checkpoint.receipt.annotation_token != current_annotation_token) continue;
        std::shared_ptr<const GpuPaintCanonicalStoreValue> value;
        const auto resolved = resolve_retained_page_proof(durable.canonical_page_owner,
            checkpoint.value, checkpoint.proof, checkpoint.receipt.store_identity, value);
        if (resolved != SurfacePaintAuthorityObligationStatus::Ready) {
            if (resolved == SurfacePaintAuthorityObligationStatus::AllocationFailure ||
                resolved == SurfacePaintAuthorityObligationStatus::PendingWork) {
                out_report.core_status = resolved;
                return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
            }
            continue;
        }
        const auto candidate = value->page_baseline();
        if (!exact_matches(candidate) || !candidate.valid() || (!candidate.page_authority &&
                (!checkpoint.origin_checkpoint || !retained_origin_kind(*value, candidate))) ||
            candidate.root_count != expected_facet_count ||
            candidate.revision.mesh_revision != expected_mesh_revision ||
            candidate.revision.domain_revision != expected_domain_revision ||
            candidate.revision != checkpoint.receipt.source_revision ||
            !valid_compatibility_receipt(current, expected_facet_count, checkpoint.receipt) ||
            (checkpoint.receipt.proof_kind == GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin &&
             (!checkpoint.origin_checkpoint || candidate.page_authority ||
              value->kind() != GpuPaintCanonicalStoreValueKind::StoreProjection ||
              !value->cpu_hierarchy_owner() ||
              !page_proof_matches(checkpoint.proof, candidate, checkpoint.receipt.store_identity)))) continue;
        if (target && target != value) {
            out_report.core_status = SurfacePaintAuthorityObligationStatus::InvalidInput;
            return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        }
        target = value; receipt = checkpoint.receipt;
    }
    if (!target) {
        if (exact_baseline) out_report.core_status = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
    }
    out_owner = durable.canonical_page_owner; out_target = std::move(target); out_receipt = std::move(receipt);
    out_report.core_status = SurfacePaintAuthorityObligationStatus::AnnotationMismatch;
    return out_report.status = GpuPaintAuthorityProjectStatus::Ready;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::rebind_published_page_checkpoint_for_painter(
    const GpuPaintAuthorityModelVolumeKey& current,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_owner,
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& checkpoint_target,
    const GpuPaintCanonicalPageBaseline& prepared_target_baseline,
    uint64_t current_annotation_token,
    GpuPaintAuthorityCompatibilityHistoryReuse& out_reuse,
    GpuPaintAuthorityProjectReport& out_report)
{
    std::shared_ptr<const GpuPaintCanonicalStoreValue> leased_target;
    GpuPaintAuthorityCompatibilityReceipt receipt;
    const auto original = checkpoint_target ? checkpoint_target->page_baseline() : GpuPaintCanonicalPageBaseline{};
    const auto lease = lease_exact_published_page_checkpoint_for_painter(current, expected_owner,
        original, current_annotation_token, leased_target, receipt, out_report);
    if (lease != GpuPaintAuthorityProjectStatus::Ready) return lease;
    bool origin_checkpoint = false;
    const auto& checkpoint_owner = m_volume_owners.find(current.volume_id)->second;
    for (const auto& item : checkpoint_owner.page_checkpoints)
        if (item.receipt.annotation_token == current_annotation_token &&
            compatibility_receipts_equal(item.receipt, receipt) &&
            (item.value.lock() == checkpoint_target ||
             page_proof_matches(item.proof, original, receipt.store_identity)))
            origin_checkpoint = origin_checkpoint || item.origin_checkpoint;
    // The official lease above may resolve a cold replacement after the old
    // weak value expires. Preserve origin kind only with its same full source
    // proof; pointer expiry must neither erase nor manufacture that authority.
    if (checkpoint_owner.canonical_page_value.lock() == checkpoint_target ||
        page_proof_matches(checkpoint_owner.canonical_page_proof, original, receipt.store_identity))
        origin_checkpoint = origin_checkpoint || checkpoint_owner.canonical_page_proof.origin_checkpoint;

    const bool exact_content = original.valid() && prepared_target_baseline.valid() &&
        original.version == prepared_target_baseline.version &&
        ((original.page_authority && prepared_target_baseline.page_authority) ||
         (origin_checkpoint && checkpoint_target && retained_origin_kind(*checkpoint_target, original))) &&
        original.root_count == prepared_target_baseline.root_count && original.revision == prepared_target_baseline.revision &&
        original.semantic_identity == prepared_target_baseline.semantic_identity &&
        original.default_state == prepared_target_baseline.default_state &&
        original.page_authority == prepared_target_baseline.page_authority &&
        original.canonical_source == prepared_target_baseline.canonical_source &&
        baseline_semantic_tree(original) == baseline_semantic_tree(prepared_target_baseline) &&
        (original.archive == prepared_target_baseline.archive ||
         (prepared_target_baseline.archive && prepared_target_baseline.archive->cold_origin.lock() == original.archive));
    if (leased_target != checkpoint_target || !same_weak_owner(leased_target, checkpoint_target) || !exact_content ||
        (prepared_target_baseline.compatibility_identity_available &&
         prepared_target_baseline.compatibility_identity != receipt.store_identity)) {
        out_report.core_status = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
    }
    try {
        auto candidate_registry = m_registry;
        auto candidate_owners = m_volume_owners;
        SurfacePaintAuthorityObligationRecord old_record;
        if (candidate_registry.query(current.volume_id, old_record) != SurfacePaintAuthorityObligationStatus::Ready)
            return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        auto core = candidate_registry.remove_volume(current.volume_id, current.mesh_hash);
        if (core != SurfacePaintAuthorityObligationStatus::Applied) {
            out_report.core_status = core; return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        }
        SurfacePaintAuthorityPublication publication;
        publication.claim.volume_id = current.volume_id; publication.claim.mesh_hash = current.mesh_hash;
        publication.claim.store_revision = prepared_target_baseline.revision;
        publication.claim.store_identity = receipt.store_identity;
        publication.barrier = receipt.barrier; publication.annotation_token = receipt.annotation_token;
        core = candidate_registry.claim(publication.claim);
        if (core == SurfacePaintAuthorityObligationStatus::Applied || core == SurfacePaintAuthorityObligationStatus::NoChange)
            core = candidate_registry.publish(publication);
        if (core != SurfacePaintAuthorityObligationStatus::Applied && core != SurfacePaintAuthorityObligationStatus::NoChange) {
            out_report.core_status = core; return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        }
        auto& owner = candidate_owners.find(current.volume_id)->second;
        owner.canonical_page_value = checkpoint_target;
        owner.canonical_page_identity = receipt.store_identity;
        auto& proof = owner.canonical_page_proof;
        proof.origin_checkpoint = origin_checkpoint;
        proof.version = prepared_target_baseline.version; proof.root_count = prepared_target_baseline.root_count;
        proof.revision = prepared_target_baseline.revision; proof.semantic_identity = prepared_target_baseline.semantic_identity;
        proof.default_state = prepared_target_baseline.default_state; proof.archive = prepared_target_baseline.archive;
        proof.canonical_source = prepared_target_baseline.canonical_source;
        proof.semantic_tree = baseline_semantic_tree(prepared_target_baseline);
        owner.compatibility_history.assign(1u, receipt); owner.compatibility_history_cursor = 0u;
        m_registry.swap(candidate_registry); m_volume_owners.swap(candidate_owners);
        out_reuse.receipt = receipt; out_reuse.rebased_barrier = receipt.barrier;
        out_report.published_barrier = receipt.barrier; out_report.published_annotation_token = receipt.annotation_token;
        out_report.core_status = SurfacePaintAuthorityObligationStatus::Applied;
        return out_report.status = GpuPaintAuthorityProjectStatus::Applied;
    } catch (const std::bad_alloc&) {
        out_report.core_status = SurfacePaintAuthorityObligationStatus::AllocationFailure;
        return out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
    }
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::lease_canonical_page_for_painter(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint32_t expected_facet_count, uint64_t expected_mesh_revision,
    uint64_t expected_domain_revision, uint64_t current_annotation_token,
    std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
    GpuPaintCanonicalPageBaseline& out_baseline,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt,
    GpuPaintAuthorityProjectReport& out_report) const
{
    return lease_canonical_page_impl(current, expected_facet_count,
        expected_mesh_revision, expected_domain_revision, current_annotation_token,
        false, out_owner, out_baseline, out_receipt, out_report);
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::lease_canonical_page_for_scene_render(
    const GpuPaintAuthorityModelVolumeKey& current,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_owner,
    const GpuPaintCanonicalPageBaseline& expected_baseline,
    uint64_t current_annotation_token,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt,
    GpuPaintAuthorityProjectReport& out_report) const
{
    if (!expected_owner || !expected_baseline.valid() || !expected_baseline.page_authority) {
        GpuPaintAuthorityProjectReport report;
        report.project_identity = current.project_identity;
        report.first_failed_object_id = current.object_id;
        report.first_failed_volume_id = current.volume_id;
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        report.core_status = SurfacePaintAuthorityObligationStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    GpuPaintCanonicalPageBaseline baseline;
    GpuPaintAuthorityCompatibilityReceipt receipt;
    const auto status = lease_canonical_page_impl(current, expected_baseline.root_count,
        expected_baseline.revision.mesh_revision, expected_baseline.revision.domain_revision,
        current_annotation_token, false, owner, baseline, receipt, out_report);
    if (status != GpuPaintAuthorityProjectStatus::Ready)
        return status;
    if (owner != expected_owner || !same_page_baseline(baseline, expected_baseline)) {
        out_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report.core_status = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        return out_report.status;
    }
    out_receipt = std::move(receipt);
    return status;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::lease_canonical_page_for_history_reconcile(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint32_t expected_facet_count, uint64_t expected_mesh_revision,
    uint64_t expected_domain_revision, uint64_t current_annotation_token,
    std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
    GpuPaintCanonicalPageBaseline& out_baseline,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt,
    GpuPaintAuthorityProjectReport& out_report) const
{
    return lease_canonical_page_impl(current, expected_facet_count,
        expected_mesh_revision, expected_domain_revision, current_annotation_token,
        true, out_owner, out_baseline, out_receipt, out_report);
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::verify_published_store_projection(
    const GpuPaintAuthorityModelVolumeKey& current,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_owner,
    const GpuPaintCanonicalPageBaseline& expected_baseline,
    uint64_t current_annotation_token,
    GpuPaintAuthorityProjectReport& out_report) const
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = current.project_identity;
    report.first_failed_object_id = current.object_id;
    report.first_failed_volume_id = current.volume_id;
    const auto finish = [&](GpuPaintAuthorityProjectStatus status,
                            SurfacePaintAuthorityObligationStatus core) {
        report.status = status; report.core_status = core;
        out_report = report; return status;
    };
    if (!on_owner_thread())
        return finish(GpuPaintAuthorityProjectStatus::WrongThread,
            SurfacePaintAuthorityObligationStatus::InvalidInput);
    if (!valid_key(current) || !expected_owner || current_annotation_token == 0u ||
        !expected_baseline.valid() || expected_baseline.page_authority ||
        !expected_baseline.cpu_store_fallback_available ||
        !expected_baseline.compatibility_identity_available || !expected_baseline.receipt ||
        expected_baseline.receipt->provenance() !=
            GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection)
        return finish(GpuPaintAuthorityProjectStatus::InvalidInput,
            SurfacePaintAuthorityObligationStatus::InvalidInput);
    if (current.project_identity != m_project_identity)
        return finish(GpuPaintAuthorityProjectStatus::ProjectMismatch,
            SurfacePaintAuthorityObligationStatus::InvalidInput);
    const auto found = m_volume_owners.find(current.volume_id);
    if (found == m_volume_owners.end())
        return finish(GpuPaintAuthorityProjectStatus::NotApplicable,
            SurfacePaintAuthorityObligationStatus::NotApplicable);
    if (found->second.object_id != current.object_id || found->second.mesh_hash != current.mesh_hash)
        return finish(GpuPaintAuthorityProjectStatus::ObjectMismatch,
            SurfacePaintAuthorityObligationStatus::InvalidInput);
    const auto value = expected_owner->current();
    if (expected_owner->page_authority_circuit_broken() || !value || !value->valid() ||
        value->kind() != GpuPaintCanonicalStoreValueKind::StoreProjection ||
        !same_page_baseline(value->page_baseline(), expected_baseline))
        return finish(GpuPaintAuthorityProjectStatus::CoreRejected,
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
    const auto& registered = found->second;
    const auto& durable = registered.canonical_store;
    if (registered.canonical_page_owner) {
        // A Published origin restored by Page Undo remains under the same
        // owner so Page redo survives close/reentry. An import seal proves only
        // unchanged Model data; a later genuine full publication may strengthen
        // its topology proof. Neither kind grants StoreProjection Page authority.
        if (durable || !same_weak_owner(registered.canonical_page_owner, expected_owner) ||
            !registered.canonical_page_proof.origin_checkpoint ||
            !canonical_page_matches(registered, expected_baseline.revision, expected_baseline.compatibility_identity) ||
            !compatibility_history_aligned(registered) || !registered.compatibility_history.front())
            return finish(GpuPaintAuthorityProjectStatus::CoreRejected,
                SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
        const auto& receipt = *registered.compatibility_history.front();
        if (!valid_compatibility_receipt(current, expected_baseline.root_count, receipt) ||
            receipt.source_revision != expected_baseline.revision ||
            receipt.store_identity != expected_baseline.compatibility_identity ||
            receipt.annotation_token != current_annotation_token || !value->cpu_hierarchy_owner() ||
            expected_baseline.receipt->store_receipt().hierarchy_shared() != value->cpu_hierarchy_owner())
            return finish(GpuPaintAuthorityProjectStatus::CoreRejected,
                SurfacePaintAuthorityObligationStatus::BarrierMismatch);
    } else if (!durable || !durable->initialized ||
        durable->facet_count != expected_baseline.root_count ||
        durable->store.revision() != expected_baseline.revision ||
        durable->store.identity() != expected_baseline.compatibility_identity ||
        durable->store.hierarchy().default_state() != expected_baseline.default_state ||
        expected_baseline.receipt->store_receipt().hierarchy_shared() != durable->store.hierarchy_shared()) {
        return finish(GpuPaintAuthorityProjectStatus::CoreRejected,
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
    }

    // Core admission validates the actual Published record and its sealed
    // barrier, including import publications with no reusable topology receipt.
    SurfacePaintAuthorityObservation observation;
    observation.volume_id = current.volume_id; observation.mesh_hash = current.mesh_hash;
    observation.store_revision = expected_baseline.revision;
    observation.store_identity = expected_baseline.compatibility_identity;
    observation.annotation_token = current_annotation_token;
    observation.has_pending_work = false;
    SurfacePaintAuthorityAdmissionToken token;
    const auto core = m_registry.admit_volume(observation, token);
    if (core != SurfacePaintAuthorityObligationStatus::Ready)
        return finish(GpuPaintAuthorityProjectStatus::CoreRejected, core);
    if (registered.canonical_page_owner &&
        registered.compatibility_history.front()->barrier != token.barrier)
        return finish(GpuPaintAuthorityProjectStatus::CoreRejected,
            SurfacePaintAuthorityObligationStatus::BarrierMismatch);
    report.published_barrier = token.barrier;
    report.published_annotation_token = token.annotation_token;
    return finish(GpuPaintAuthorityProjectStatus::Ready, core);
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::lease_canonical_page_impl(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint32_t expected_facet_count, uint64_t expected_mesh_revision,
    uint64_t expected_domain_revision, uint64_t current_annotation_token,
    bool history_reconcile,
    std::shared_ptr<GpuPaintCanonicalStoreOwner>& out_owner,
    GpuPaintCanonicalPageBaseline& out_baseline,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt,
    GpuPaintAuthorityProjectReport& out_report) const
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = current.project_identity;
    report.first_failed_object_id = current.object_id;
    report.first_failed_volume_id = current.volume_id;
    auto finish = [&](GpuPaintAuthorityProjectStatus status,
                      SurfacePaintAuthorityObligationStatus core) {
        report.status = status; report.core_status = core; out_report = report;
        return status;
    };
    if (!on_owner_thread())
        return finish(GpuPaintAuthorityProjectStatus::WrongThread,
            SurfacePaintAuthorityObligationStatus::InvalidInput);
    if (!valid_key(current) || expected_facet_count == 0u || current_annotation_token == 0u)
        return finish(GpuPaintAuthorityProjectStatus::InvalidInput,
            SurfacePaintAuthorityObligationStatus::InvalidInput);
    if (current.project_identity != m_project_identity)
        return finish(GpuPaintAuthorityProjectStatus::ProjectMismatch,
            SurfacePaintAuthorityObligationStatus::InvalidInput);
    const auto found = m_volume_owners.find(current.volume_id);
    if (found == m_volume_owners.end())
        return finish(GpuPaintAuthorityProjectStatus::NotApplicable,
            SurfacePaintAuthorityObligationStatus::NotApplicable);
    const VolumeOwner& owner = found->second;
    if (owner.object_id != current.object_id || owner.mesh_hash != current.mesh_hash)
        return finish(GpuPaintAuthorityProjectStatus::ObjectMismatch,
            SurfacePaintAuthorityObligationStatus::InvalidInput);
    if (!owner.canonical_page_owner)
        return finish(GpuPaintAuthorityProjectStatus::NotApplicable,
            SurfacePaintAuthorityObligationStatus::NotApplicable);
    SurfacePaintAuthorityObligationRecord record;
    const auto query = m_registry.query(current.volume_id, record);
    if (query != SurfacePaintAuthorityObligationStatus::Ready)
        return finish(GpuPaintAuthorityProjectStatus::CoreRejected, query);
    report.published_barrier = record.barrier;
    report.published_annotation_token = record.annotation_token;
    if (record.route != SurfacePaintAuthorityRoute::Published)
        return finish(GpuPaintAuthorityProjectStatus::CoreRejected,
            record.route == SurfacePaintAuthorityRoute::PublicationRequired ?
                SurfacePaintAuthorityObligationStatus::PublicationRequired :
                SurfacePaintAuthorityObligationStatus::InvalidInput);
    if ((!history_reconcile && current_annotation_token != record.annotation_token) ||
        (history_reconcile && current_annotation_token == record.annotation_token))
        return finish(GpuPaintAuthorityProjectStatus::CoreRejected,
            history_reconcile ? SurfacePaintAuthorityObligationStatus::InvalidInput :
                SurfacePaintAuthorityObligationStatus::AnnotationMismatch);
    const auto baseline = owner.canonical_page_owner->current_page_baseline();
    if (!baseline.valid() || (!baseline.page_authority &&
            (!owner.canonical_page_proof.origin_checkpoint || !retained_origin_kind(*owner.canonical_page_owner->current(), baseline))) ||
        baseline.root_count != expected_facet_count ||
        baseline.revision.mesh_revision != expected_mesh_revision ||
        baseline.revision.domain_revision != expected_domain_revision ||
        !canonical_page_matches(owner, record.store_revision, record.store_identity) ||
        !compatibility_history_aligned(owner) || !owner.compatibility_history.front())
        return finish(GpuPaintAuthorityProjectStatus::CoreRejected,
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
    const auto& receipt = *owner.compatibility_history.front();
    if (receipt.source_revision != record.store_revision || receipt.store_identity != record.store_identity ||
        receipt.barrier != record.barrier || receipt.annotation_token != record.annotation_token ||
        !valid_compatibility_receipt(current, expected_facet_count, receipt) ||
        (receipt.proof_kind == GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin &&
         (!owner.canonical_page_proof.origin_checkpoint || baseline.page_authority ||
          owner.canonical_page_owner->current()->kind() != GpuPaintCanonicalStoreValueKind::StoreProjection ||
          !owner.canonical_page_owner->current()->cpu_hierarchy_owner())))
        return finish(GpuPaintAuthorityProjectStatus::CoreRejected,
            SurfacePaintAuthorityObligationStatus::BarrierMismatch);
    // All values are immutable/shared; these assignments neither allocate a
    // projection nor keep the original raw archive alive after a cold adoption.
    out_owner = owner.canonical_page_owner;
    out_baseline = baseline;
    out_receipt = receipt;
    return finish(GpuPaintAuthorityProjectStatus::Ready, history_reconcile ?
        SurfacePaintAuthorityObligationStatus::AnnotationMismatch :
        SurfacePaintAuthorityObligationStatus::Ready);
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::restore_canonical_store_impl(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint32_t expected_facet_count,
    uint64_t expected_mesh_revision,
    uint64_t expected_domain_revision,
    uint64_t current_annotation_token,
    RestoreMode mode,
    GpuPaintSparseHierarchyStoreOwner& out_store,
    GpuPaintAuthorityProjectReport& out_report) const
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = current.project_identity;
    report.first_failed_object_id = current.object_id;
    report.first_failed_volume_id = current.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    const bool pending_publication =
        mode == RestoreMode::PendingPublication;
    const bool history_reconcile =
        mode == RestoreMode::PublishedHistory;
    const bool scene_render = mode == RestoreMode::SceneRender;
    const bool publication_lease = mode == RestoreMode::CompatibilityPublication;
    const bool current_value_lease = scene_render || publication_lease ||
        mode == RestoreMode::SceneReplacement;
    if (!valid_key(current) || expected_facet_count == 0u ||
        (!pending_publication && !current_value_lease &&
         current_annotation_token == 0u)) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (current.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    const auto found = m_volume_owners.find(current.volume_id);
    if (found == m_volume_owners.end()) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    if (found->second.object_id != current.object_id ||
        found->second.mesh_hash != current.mesh_hash) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }
    if (!found->second.canonical_store.has_value()) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    SurfacePaintAuthorityObligationRecord record;
    const SurfacePaintAuthorityObligationStatus query_status =
        m_registry.query(current.volume_id, record);
    if (query_status != SurfacePaintAuthorityObligationStatus::Ready) {
        report.core_status = query_status;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }
    const bool record_pending =
        record.route == SurfacePaintAuthorityRoute::PublicationRequired;
    const bool record_published =
        record.route == SurfacePaintAuthorityRoute::Published;
    const bool route_matches = current_value_lease ?
        (record_pending || record_published) :
        ((!pending_publication && record_published) ||
         (pending_publication && record_pending));
    if (!route_matches) {
        report.core_status =
            record.route == SurfacePaintAuthorityRoute::PublicationRequired ?
                SurfacePaintAuthorityObligationStatus::PublicationRequired :
                SurfacePaintAuthorityObligationStatus::InvalidInput;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }
    report.published_barrier = record.barrier;
    report.published_annotation_token = record.annotation_token;
    if (current_value_lease && record_published &&
        !(mode == RestoreMode::SceneReplacement && current_annotation_token != 0u)) {
        // Published authority is already represented by the complete exact
        // legacy annotation consumed by the ordinary renderer. This decision
        // deliberately does not hash that potentially huge annotation on a
        // render frame. Complete replacement may instead use an O(1) token
        // supplied by a timestamp-checked published owner; it is checked below.
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    const bool compatibility_is_pending =
        pending_publication || (current_value_lease && record_pending);
    if (!compatibility_is_pending &&
        ((scene_render &&
          current_annotation_token != record.annotation_token) ||
         (!scene_render && !history_reconcile &&
          record.annotation_token != current_annotation_token) ||
         (!scene_render && history_reconcile &&
          record.annotation_token == current_annotation_token))) {
        report.core_status =
            (!scene_render && history_reconcile) ?
                SurfacePaintAuthorityObligationStatus::InvalidInput :
                SurfacePaintAuthorityObligationStatus::AnnotationMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }
    const GpuPaintSparseHierarchyStoreOwner& durable =
        *found->second.canonical_store;
    if (!durable.initialized || durable.facet_count != expected_facet_count ||
        durable.store.revision().mesh_revision != expected_mesh_revision ||
        durable.store.revision().domain_revision != expected_domain_revision ||
        durable.store.revision() != record.store_revision ||
        durable.store.identity() != record.store_identity) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }
    if (scene_render &&
        durable.store.hierarchy().default_state() !=
            SurfacePaintState::Inherited) {
        // A sparse pass over an ordinary full-value Store cannot represent a
        // cell erased back to its implicit Unpainted default over an older
        // legacy baseline. Only Inherited Stores retain every such override as
        // an explicit node. Complete values require SceneReplacement, whose
        // renderer covers every root including the implicit default.
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    try {
        GpuPaintSparseHierarchyStoreOwner candidate;
        if (current_value_lease) {
            candidate.initialized = durable.initialized;
            candidate.reseed_count = durable.reseed_count;
            candidate.facet_count = durable.facet_count;
            candidate.last_stroke_id = durable.last_stroke_id;
            candidate.store = durable.store.current_value_without_history();
        } else {
            candidate = durable;
        }
        out_store = std::move(candidate);
        report.core_status = compatibility_is_pending ?
            SurfacePaintAuthorityObligationStatus::PublicationRequired :
            (history_reconcile ?
                 SurfacePaintAuthorityObligationStatus::AnnotationMismatch :
                 SurfacePaintAuthorityObligationStatus::Ready);
        report.status = GpuPaintAuthorityProjectStatus::Ready;
        out_report = report;
        return report.status;
    } catch (const std::bad_alloc&) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::AllocationFailure;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::observe_volume(
    const GpuPaintAuthorityModelVolumeKey& current,
    uint64_t current_annotation_token,
    bool has_pending_work,
    GpuPaintAuthorityProjectObservation& out_observation,
    GpuPaintAuthorityProjectReport& out_report) const
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = current.project_identity;
    report.first_failed_object_id = current.object_id;
    report.first_failed_volume_id = current.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (!valid_key(current)) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (current.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }

    GpuPaintAuthorityProjectObservation candidate;
    candidate.key = current;
    candidate.authority.volume_id = current.volume_id;
    candidate.authority.mesh_hash = current.mesh_hash;
    candidate.authority.annotation_token = current_annotation_token;
    candidate.authority.has_pending_work = has_pending_work;
    const auto owner = m_volume_owners.find(current.volume_id);
    if (owner == m_volume_owners.end()) {
        out_observation = candidate;
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    if (owner->second.object_id != current.object_id ||
        owner->second.mesh_hash != current.mesh_hash) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }
    SurfacePaintAuthorityObligationRecord record;
    const SurfacePaintAuthorityObligationStatus query_status =
        m_registry.query(current.volume_id, record);
    if (query_status != SurfacePaintAuthorityObligationStatus::Ready) {
        report.core_status = query_status;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }
    candidate.authority.store_revision = record.store_revision;
    candidate.authority.store_identity = record.store_identity;
    out_observation = candidate;
    report.core_status = SurfacePaintAuthorityObligationStatus::Ready;
    report.status = GpuPaintAuthorityProjectStatus::Ready;
    out_report = report;
    return report.status;
}

GpuPaintAuthorityProjectStatus
GpuPaintAuthorityProjectRegistry::admit_volume(
    const GpuPaintAuthorityProjectObservation& observation,
    SurfacePaintAuthorityAdmissionToken& out_token,
    GpuPaintAuthorityProjectReport& out_report) const
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = observation.key.project_identity;
    report.first_failed_object_id = observation.key.object_id;
    report.first_failed_volume_id = observation.key.volume_id;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (!valid_key(observation.key) ||
        observation.authority.volume_id != observation.key.volume_id ||
        observation.authority.mesh_hash != observation.key.mesh_hash) {
        report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
        out_report = report;
        return report.status;
    }
    if (observation.key.project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }
    const auto owner = m_volume_owners.find(observation.key.volume_id);
    if (owner == m_volume_owners.end()) {
        report.status = GpuPaintAuthorityProjectStatus::NotApplicable;
        report.core_status =
            SurfacePaintAuthorityObligationStatus::NotApplicable;
        out_report = report;
        return report.status;
    }
    if (owner->second.object_id != observation.key.object_id ||
        owner->second.mesh_hash != observation.key.mesh_hash) {
        report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
        out_report = report;
        return report.status;
    }
    const bool exact_store = owner->second.canonical_store && owner->second.canonical_store->initialized &&
        owner->second.canonical_store->store.revision() == observation.authority.store_revision &&
        owner->second.canonical_store->store.identity() == observation.authority.store_identity;
    if (!exact_store && !canonical_page_matches(owner->second,
            observation.authority.store_revision, observation.authority.store_identity)) {
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        report.core_status =
            SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
        out_report = report;
        return report.status;
    }

    const SurfacePaintAuthorityObligationStatus core =
        m_registry.admit_volume(observation.authority, out_token);
    const GpuPaintAuthorityProjectStatus status =
        map_core_status(core, report);
    if (status == GpuPaintAuthorityProjectStatus::Ready) {
        report.published_barrier = out_token.barrier;
        report.published_annotation_token = out_token.annotation_token;
    }
    out_report = report;
    return status;
}

GpuPaintAuthorityProjectStatus GpuPaintAuthorityProjectRegistry::admit_all(
    uint64_t expected_project_identity,
    const std::vector<GpuPaintAuthorityProjectObservation>& observations,
    std::vector<SurfacePaintAuthorityAdmissionToken>& out_tokens,
    GpuPaintAuthorityProjectReport& out_report) const
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = expected_project_identity;
    if (!on_owner_thread()) {
        report.status = GpuPaintAuthorityProjectStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (expected_project_identity == kGpuPaintAuthorityInvalidProjectIdentity ||
        expected_project_identity != m_project_identity) {
        report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
        out_report = report;
        return report.status;
    }

    std::vector<SurfacePaintAuthorityObservation> core_observations;
    try {
        core_observations.reserve(observations.size());
        std::set<uint64_t> seen;
        for (const GpuPaintAuthorityProjectObservation& observation :
             observations) {
            const GpuPaintAuthorityModelVolumeKey& key = observation.key;
            if (!valid_key(key) || key.project_identity != m_project_identity ||
                key.volume_id != observation.authority.volume_id ||
                key.mesh_hash != observation.authority.mesh_hash) {
                report.status = GpuPaintAuthorityProjectStatus::InvalidInput;
                report.first_failed_object_id = key.object_id;
                report.first_failed_volume_id = key.volume_id;
                out_report = report;
                return report.status;
            }
            if (!seen.insert(key.volume_id).second) {
                report.core_status =
                    SurfacePaintAuthorityObligationStatus::DuplicateVolume;
                report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
                report.first_failed_object_id = key.object_id;
                report.first_failed_volume_id = key.volume_id;
                out_report = report;
                return report.status;
            }
            const auto found = m_volume_owners.find(key.volume_id);
            if (found != m_volume_owners.end() &&
                (found->second.object_id != key.object_id ||
                 found->second.mesh_hash != key.mesh_hash)) {
                report.status = GpuPaintAuthorityProjectStatus::ObjectMismatch;
                report.first_failed_object_id = key.object_id;
                report.first_failed_volume_id = key.volume_id;
                out_report = report;
                return report.status;
            }
            if (found != m_volume_owners.end() && found->second.canonical_page_owner &&
                !canonical_page_matches(found->second, observation.authority.store_revision,
                    observation.authority.store_identity)) {
                report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
                report.core_status = SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
                report.first_failed_object_id = key.object_id; report.first_failed_volume_id = key.volume_id;
                out_report = report; return report.status;
            }
            core_observations.emplace_back(observation.authority);
        }
    } catch (const std::bad_alloc&) {
        report.core_status =
            SurfacePaintAuthorityObligationStatus::AllocationFailure;
        report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        out_report = report;
        return report.status;
    }

    SurfacePaintAuthorityAdmissionReport core_report;
    const SurfacePaintAuthorityObligationStatus core =
        m_registry.admit_all(core_observations, out_tokens, core_report);
    report.first_failed_volume_id = core_report.first_failed_volume_id;
    if (core_report.first_failed_volume_id !=
        kSurfacePaintAuthorityInvalidVolumeId) {
        const auto owner = m_volume_owners.find(
            core_report.first_failed_volume_id);
        if (owner != m_volume_owners.end())
            report.first_failed_object_id = owner->second.object_id;
    }
    const GpuPaintAuthorityProjectStatus status =
        map_core_status(core, report);
    out_report = report;
    return status;
}

GpuPaintAuthorityProjectRegistry& gpu_paint_authority_project_registry(GpuPaintAnnotationTarget target)
{
    // Stable process-lifetime partitions; copying/swapping a private registry
    // publishes only one annotation and cannot replace another tool's history.
    static std::array<GpuPaintAuthorityProjectRegistry, 4> registries = {
        GpuPaintAuthorityProjectRegistry(GpuPaintAnnotationTarget::MmuSegmentation),
        GpuPaintAuthorityProjectRegistry(GpuPaintAnnotationTarget::FdmSupports),
        GpuPaintAuthorityProjectRegistry(GpuPaintAnnotationTarget::Seam),
        GpuPaintAuthorityProjectRegistry(GpuPaintAnnotationTarget::FuzzySkin)};
    return registries.at(static_cast<size_t>(target));
}

void gpu_paint_reset_project_registries(uint64_t project_identity)
{
    for (auto target : surface_paint_annotation_targets) {
        GpuPaintAuthorityProjectReport report;
        gpu_paint_authority_project_registry(target).reset_project(project_identity, report);
    }
}

void gpu_paint_retire_project_native_owners(uint64_t project_identity) noexcept
{
    for (auto target : surface_paint_annotation_targets)
        gpu_paint_authority_project_registry(target).retire_native_owners(project_identity);
}

void gpu_paint_clear_project_registries(uint64_t project_identity)
{
    for (auto target : surface_paint_annotation_targets) {
        GpuPaintAuthorityProjectReport report;
        auto& registry = gpu_paint_authority_project_registry(target);
        if (registry.project_identity() == project_identity)
            registry.clear_project(project_identity, report);
    }
}

} // namespace GUI
} // namespace Slic3r
