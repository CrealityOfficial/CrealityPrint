#include "SurfacePaintStore.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <utility>

namespace Slic3r {
namespace {

// Fixed units make admission reproducible across STL implementations. The
// accounting version, rather than sizeof(std::map node), owns their semantics.
constexpr uint64_t kAccountedStoreMetadataBytes  = 128u;
constexpr uint64_t kAccountedVolumeMetadataBytes = 128u;
constexpr uint64_t kAccountedHierarchyNodeBytes  = 64u;

uint64_t saturating_add(uint64_t first, uint64_t second)
{
    return second > std::numeric_limits<uint64_t>::max() - first ? std::numeric_limits<uint64_t>::max() : first + second;
}

uint64_t saturating_multiply(uint64_t first, uint64_t second)
{
    return first != 0u && second > std::numeric_limits<uint64_t>::max() / first ? std::numeric_limits<uint64_t>::max() : first * second;
}

void fnv1a_append_byte(uint64_t& hash, uint8_t value)
{
    constexpr uint64_t kFnvPrime = 1099511628211ULL;
    hash ^= value;
    hash *= kFnvPrime;
}

template<typename Integer> void fnv1a_append_little_endian(uint64_t& hash, Integer value)
{
    for (size_t byte_idx = 0u; byte_idx < sizeof(Integer); ++byte_idx)
        fnv1a_append_byte(hash, static_cast<uint8_t>((value >> (8u * byte_idx)) & static_cast<Integer>(0xffu)));
}

bool surface_paint_store_edit_kind_is_valid(SurfacePaintStoreEditKind kind)
{
    return kind == SurfacePaintStoreEditKind::WriteUniform || kind == SurfacePaintStoreEditKind::WriteLeaf;
}

} // namespace

bool SurfacePaintStoreRevision::operator==(const SurfacePaintStoreRevision& other) const
{
    return mesh_revision == other.mesh_revision && domain_revision == other.domain_revision && commit_revision == other.commit_revision;
}

SurfacePaintStoreBudget SurfacePaintStoreBudget::unlimited() { return {}; }

const char* surface_paint_store_result_name(SurfacePaintStoreResult result)
{
    switch (result) {
    case SurfacePaintStoreResult::Applied: return "Applied";
    case SurfacePaintStoreResult::NoChange: return "NoChange";
    case SurfacePaintStoreResult::RevisionMismatch: return "RevisionMismatch";
    case SurfacePaintStoreResult::InvalidInput: return "InvalidInput";
    case SurfacePaintStoreResult::VolumeNotFound: return "VolumeNotFound";
    case SurfacePaintStoreResult::FacetOutOfRange: return "FacetOutOfRange";
    case SurfacePaintStoreResult::HierarchyRejected: return "HierarchyRejected";
    case SurfacePaintStoreResult::BudgetExceeded: return "BudgetExceeded";
    }
    return "Unknown";
}

bool SurfacePaintStoreVolumeSnapshot::operator==(const SurfacePaintStoreVolumeSnapshot& other) const
{
    return volume_id == other.volume_id && facet_count == other.facet_count && hierarchy == other.hierarchy;
}

bool SurfacePaintStoreSnapshot::operator==(const SurfacePaintStoreSnapshot& other) const
{
    return snapshot_version == other.snapshot_version && revision == other.revision && volumes == other.volumes &&
           logical_hash == other.logical_hash;
}

uint64_t surface_paint_store_logical_hash(const SurfacePaintStoreSnapshot& snapshot)
{
    // Encode fields rather than object bytes so compiler padding, host endian,
    // and std::map node placement cannot change the logical comparison hash.
    constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
    uint64_t           hash            = kFnvOffsetBasis;
    fnv1a_append_little_endian(hash, kSurfacePaintStoreHashVersion);
    fnv1a_append_little_endian(hash, snapshot.snapshot_version);
    fnv1a_append_little_endian(hash, static_cast<uint64_t>(snapshot.volumes.size()));
    for (const SurfacePaintStoreVolumeSnapshot& volume : snapshot.volumes) {
        fnv1a_append_little_endian(hash, volume.volume_id);
        fnv1a_append_little_endian(hash, volume.facet_count);
        fnv1a_append_little_endian(hash, volume.hierarchy.snapshot_version);
        fnv1a_append_byte(hash, static_cast<uint8_t>(volume.hierarchy.default_state));
        fnv1a_append_little_endian(hash, static_cast<uint64_t>(volume.hierarchy.nodes.size()));
        for (const SurfacePaintHierarchyNodeSnapshot& node : volume.hierarchy.nodes) {
            fnv1a_append_little_endian(hash, node.key.facet_id);
            fnv1a_append_little_endian(hash, node.key.level);
            fnv1a_append_little_endian(hash, node.key.child_path);
            fnv1a_append_byte(hash, static_cast<uint8_t>(node.kind));
            fnv1a_append_byte(hash, static_cast<uint8_t>(node.state));
            fnv1a_append_byte(hash, static_cast<uint8_t>(node.subdivision));
        }
    }
    return hash;
}

SurfacePaintStoreResult SurfacePaintStore::build_shadow(const SurfacePaintStoreRevision&                revision,
                                                        const SurfacePaintStoreBudget&                  budget,
                                                        const std::vector<SurfacePaintStoreVolumeSeed>& seeds,
                                                        SurfacePaintStore&                              out_store)
{
    SurfacePaintStore candidate;
    candidate.m_revision = revision;
    candidate.m_budget   = budget;

    for (const SurfacePaintStoreVolumeSeed& seed : seeds) {
        if (seed.volume_id == kSurfacePaintInvalidVolumeId || seed.facet_count == 0u || !surface_paint_state_is_valid(seed.default_state) ||
            candidate.m_volumes.count(seed.volume_id) != 0u)
            return SurfacePaintStoreResult::InvalidInput;

        auto [volume_position, inserted] = candidate.m_volumes.emplace(seed.volume_id, VolumeRecord(seed.facet_count, seed.default_state));
        if (!inserted)
            return SurfacePaintStoreResult::InvalidInput;
        if (!candidate.within_budget(candidate.memory_usage()))
            return SurfacePaintStoreResult::BudgetExceeded;

        VolumeRecord&      volume = volume_position->second;
        std::set<uint32_t> seeded_facets;
        for (const SurfacePaintUniformFacetSeed& facet : seed.uniform_facets) {
            if (facet.facet_id >= seed.facet_count)
                return SurfacePaintStoreResult::FacetOutOfRange;
            if (!surface_paint_state_is_valid(facet.state) || !seeded_facets.insert(facet.facet_id).second)
                return SurfacePaintStoreResult::InvalidInput;
            if (facet.state != seed.default_state &&
                !volume.hierarchy.write_uniform(surface_paint_root_cell_key(facet.facet_id), facet.state))
                return SurfacePaintStoreResult::HierarchyRejected;
            if (!candidate.within_budget(candidate.memory_usage()))
                return SurfacePaintStoreResult::BudgetExceeded;
        }
    }

    if (!candidate.within_budget(candidate.memory_usage()))
        return SurfacePaintStoreResult::BudgetExceeded;
    out_store = std::move(candidate);
    return SurfacePaintStoreResult::Applied;
}

SurfacePaintStoreResult SurfacePaintStore::build_shadow_from_snapshot(const SurfacePaintStoreRevision& revision,
                                                                     const SurfacePaintStoreBudget& budget,
                                                                     const SurfacePaintStoreVolumeSnapshot& volume,
                                                                     SurfacePaintStore& out_store)
{
    const auto& snapshot = volume.hierarchy;
    if (volume.volume_id == kSurfacePaintInvalidVolumeId || !volume.facet_count ||
        !surface_paint_state_is_valid(snapshot.default_state) ||
        !surface_paint_hierarchy_snapshot_is_valid(snapshot))
        return SurfacePaintStoreResult::InvalidInput;
    for (const auto& node : snapshot.nodes) {
        if (node.key.facet_id >= volume.facet_count)
            return SurfacePaintStoreResult::FacetOutOfRange;
        if (node.kind == SurfacePaintHierarchyNodeKind::Uniform && !surface_paint_state_is_valid(node.state))
            return SurfacePaintStoreResult::InvalidInput;
    }
    SurfacePaintStore candidate;
    candidate.m_revision = revision;
    candidate.m_budget = budget;
    auto& record = candidate.m_volumes[volume.volume_id];
    record.facet_count = volume.facet_count;
    if (!surface_paint_hierarchy_from_canonical_snapshot(snapshot, record.hierarchy))
        return SurfacePaintStoreResult::HierarchyRejected;
    if (!candidate.within_budget(candidate.memory_usage()))
        return SurfacePaintStoreResult::BudgetExceeded;
    out_store = std::move(candidate);
    return SurfacePaintStoreResult::Applied;
}

SurfacePaintStoreResult SurfacePaintStore::build_shadow_from_normalized(const SurfacePaintStoreRevision&                          revision,
                                                                        const SurfacePaintStoreBudget&                            budget,
                                                                        const std::vector<SurfacePaintStoreNormalizedVolumeSeed>& seeds,
                                                                        SurfacePaintStore&                                        out_store)
{
    SurfacePaintStore candidate;
    candidate.m_revision = revision;
    candidate.m_budget   = budget;

    for (const SurfacePaintStoreNormalizedVolumeSeed& seed : seeds) {
        if (seed.volume_id == kSurfacePaintInvalidVolumeId || seed.facet_count == 0u || !surface_paint_state_is_valid(seed.default_state) ||
            candidate.m_volumes.count(seed.volume_id) != 0u)
            return SurfacePaintStoreResult::InvalidInput;

        std::vector<SurfacePaintNormalizedLeafSeed> leaves = seed.normalized_leaves;
        std::sort(leaves.begin(), leaves.end(), [](const SurfacePaintNormalizedLeafSeed& lhs, const SurfacePaintNormalizedLeafSeed& rhs) {
            if (lhs.key.level != rhs.key.level)
                return lhs.key.level < rhs.key.level;
            return lhs.key < rhs.key;
        });
        std::set<SurfacePaintCellKey> accepted_keys;
        for (const SurfacePaintNormalizedLeafSeed& leaf : leaves) {
            if (!surface_paint_cell_key_is_valid(leaf.key) || leaf.key.facet_id >= seed.facet_count ||
                !surface_paint_state_is_valid(leaf.state) || accepted_keys.count(leaf.key) != 0u)
                return leaf.key.facet_id >= seed.facet_count ? SurfacePaintStoreResult::FacetOutOfRange :
                                                               SurfacePaintStoreResult::InvalidInput;

            SurfacePaintCellKey ancestor = leaf.key;
            while (ancestor.level > 0u) {
                SurfacePaintCellKey parent;
                if (!surface_paint_parent_cell_key(ancestor, parent))
                    return SurfacePaintStoreResult::HierarchyRejected;
                if (accepted_keys.count(parent) != 0u)
                    return SurfacePaintStoreResult::InvalidInput;
                ancestor = parent;
            }
            accepted_keys.insert(leaf.key);
        }

        auto [volume_position, inserted] = candidate.m_volumes.emplace(seed.volume_id, VolumeRecord(seed.facet_count, seed.default_state));
        if (!inserted)
            return SurfacePaintStoreResult::InvalidInput;
        if (!candidate.within_budget(candidate.memory_usage()))
            return SurfacePaintStoreResult::BudgetExceeded;

        VolumeRecord& volume = volume_position->second;
        for (const SurfacePaintNormalizedLeafSeed& leaf : leaves) {
            // Default leaves need no node. A non-default descendant will
            // materialize its inherited default siblings when required.
            if (leaf.state == seed.default_state)
                continue;
            if (!volume.hierarchy.write_leaf(leaf.key, leaf.state))
                return SurfacePaintStoreResult::HierarchyRejected;
            if (!candidate.within_budget(candidate.memory_usage()))
                return SurfacePaintStoreResult::BudgetExceeded;
        }
    }

    if (!candidate.within_budget(candidate.memory_usage()))
        return SurfacePaintStoreResult::BudgetExceeded;
    out_store = std::move(candidate);
    return SurfacePaintStoreResult::Applied;
}

SurfacePaintStore SurfacePaintStore::clone() const { return *this; }

SurfacePaintStoreResult SurfacePaintStore::apply_edit(const SurfacePaintStoreRevision& expected_revision, const SurfacePaintStoreEdit& edit)
{
    if (expected_revision != m_revision)
        return SurfacePaintStoreResult::RevisionMismatch;
    if (!surface_paint_store_edit_kind_is_valid(edit.kind) || edit.volume_id == kSurfacePaintInvalidVolumeId ||
        !surface_paint_cell_key_is_valid(edit.key) || !surface_paint_state_is_valid(edit.state))
        return SurfacePaintStoreResult::InvalidInput;

    const VolumeMap::const_iterator current_volume = m_volumes.find(edit.volume_id);
    if (current_volume == m_volumes.end())
        return SurfacePaintStoreResult::VolumeNotFound;
    if (edit.key.facet_id >= current_volume->second.facet_count)
        return SurfacePaintStoreResult::FacetOutOfRange;

    // Mutate a private candidate so hierarchy rejection, revision overflow, or
    // budget failure cannot expose a partially refined shadow to the caller.
    SurfacePaintStore                   candidate = *this;
    VolumeRecord&                       volume    = candidate.m_volumes.find(edit.volume_id)->second;
    const SurfacePaintHierarchySnapshot before    = volume.hierarchy.snapshot();
    const bool written = edit.kind == SurfacePaintStoreEditKind::WriteUniform ? volume.hierarchy.write_uniform(edit.key, edit.state) :
                                                                                volume.hierarchy.write_leaf(edit.key, edit.state);
    if (!written)
        return SurfacePaintStoreResult::HierarchyRejected;
    if (volume.hierarchy.snapshot() == before)
        return SurfacePaintStoreResult::NoChange;
    if (candidate.m_revision.commit_revision == std::numeric_limits<uint64_t>::max())
        return SurfacePaintStoreResult::InvalidInput;

    ++candidate.m_revision.commit_revision;
    if (!candidate.within_budget(candidate.memory_usage()))
        return SurfacePaintStoreResult::BudgetExceeded;
    *this = std::move(candidate);
    return SurfacePaintStoreResult::Applied;
}

bool SurfacePaintStore::query(SurfacePaintVolumeId                   volume_id,
                              uint32_t                               facet_id,
                              const SurfacePaintRationalBarycentric& point,
                              SurfacePaintCellKey&                   out_key,
                              SurfacePaintState&                     out_state) const
{
    const VolumeMap::const_iterator volume = m_volumes.find(volume_id);
    return volume != m_volumes.end() && facet_id < volume->second.facet_count &&
           volume->second.hierarchy.query(facet_id, point, out_key, out_state);
}

bool SurfacePaintStore::resolve_visible_state(SurfacePaintVolumeId       volume_id,
                                              const SurfacePaintCellKey& key,
                                              SurfacePaintState&         out_state) const
{
    const VolumeMap::const_iterator volume = m_volumes.find(volume_id);
    return volume != m_volumes.end() && key.facet_id < volume->second.facet_count &&
           volume->second.hierarchy.resolve_visible_state(key, out_state);
}

SurfacePaintStoreResult SurfacePaintStore::compare_shadow_queries(const std::vector<SurfacePaintStoreQueryReference>& references,
                                                                  SurfacePaintStoreQueryComparison&                   out_comparison) const
{
    SurfacePaintStoreQueryComparison comparison;
    comparison.query_count = static_cast<uint64_t>(references.size());
    for (size_t reference_idx = 0u; reference_idx < references.size(); ++reference_idx) {
        const SurfacePaintStoreQueryReference& reference = references[reference_idx];
        if (reference.volume_id == kSurfacePaintInvalidVolumeId || !surface_paint_state_is_valid(reference.expected_state) ||
            !surface_paint_rational_barycentric_is_valid(reference.point))
            return SurfacePaintStoreResult::InvalidInput;

        const VolumeMap::const_iterator volume = m_volumes.find(reference.volume_id);
        if (volume == m_volumes.end())
            return SurfacePaintStoreResult::VolumeNotFound;
        if (reference.facet_id >= volume->second.facet_count)
            return SurfacePaintStoreResult::FacetOutOfRange;

        SurfacePaintCellKey key;
        SurfacePaintState   state = SurfacePaintState::Invalid;
        if (!volume->second.hierarchy.query(reference.facet_id, reference.point, key, state))
            return SurfacePaintStoreResult::HierarchyRejected;
        if (state != reference.expected_state) {
            if (comparison.mismatch_count == 0u)
                comparison.first_mismatch_index = static_cast<uint64_t>(reference_idx);
            ++comparison.mismatch_count;
        }
    }
    out_comparison = comparison;
    return SurfacePaintStoreResult::Applied;
}

SurfacePaintStoreMemoryUsage SurfacePaintStore::memory_usage() const
{
    SurfacePaintStoreMemoryUsage usage;
    usage.registered_volume_count = static_cast<uint64_t>(m_volumes.size());
    usage.store_metadata_bytes    = kAccountedStoreMetadataBytes;
    for (const auto& volume : m_volumes) {
        usage.registered_facet_count = saturating_add(usage.registered_facet_count, volume.second.facet_count);
        usage.explicit_node_count    = saturating_add(usage.explicit_node_count, volume.second.hierarchy.explicit_node_count());
    }
    usage.volume_metadata_bytes = saturating_multiply(usage.registered_volume_count, kAccountedVolumeMetadataBytes);
    usage.hierarchy_node_bytes  = saturating_multiply(usage.explicit_node_count, kAccountedHierarchyNodeBytes);
    usage.total_accounted_bytes = saturating_add(saturating_add(usage.store_metadata_bytes, usage.volume_metadata_bytes),
                                                 usage.hierarchy_node_bytes);
    return usage;
}

SurfacePaintStoreSnapshot SurfacePaintStore::snapshot() const
{
    SurfacePaintStoreSnapshot result;
    result.revision = m_revision;
    result.volumes.reserve(m_volumes.size());
    for (const auto& volume : m_volumes)
        result.volumes.push_back({volume.first, volume.second.facet_count, volume.second.hierarchy.snapshot()});
    result.logical_hash = surface_paint_store_logical_hash(result);
    return result;
}

uint64_t SurfacePaintStore::logical_hash() const { return snapshot().logical_hash; }

bool SurfacePaintStore::within_budget(const SurfacePaintStoreMemoryUsage& usage) const
{
    return usage.explicit_node_count <= m_budget.max_explicit_nodes && usage.total_accounted_bytes <= m_budget.max_accounted_bytes;
}

} // namespace Slic3r
