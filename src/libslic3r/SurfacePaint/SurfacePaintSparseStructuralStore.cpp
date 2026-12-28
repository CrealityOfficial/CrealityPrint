#include "SurfacePaintSparseStructuralStore.hpp"

#include "libslic3r/PaintProfiling.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <type_traits>
#include <utility>

namespace Slic3r {
namespace {

constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime       = 1099511628211ULL;

bool sparse_structural_full_verify_enabled()
{
    const char* value = std::getenv("CREALITY_PAINT_FULL_STORE_VERIFY");
    // Preserve existing diagnostic configurations; this checks Store identity
    // and does not enable a Journal producer or replay backend.
    if (!value) value = std::getenv("CREALITY_PAINT_FULL_JOURNAL_VERIFY");
    if (value) return std::strtol(value, nullptr, 10) != 0;
    return false;
}

void log_elapsed_us(const char* phase,
                    std::chrono::steady_clock::time_point start)
{
    const auto end = std::chrono::steady_clock::now();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=" << phase << " elapsed_us="
            << std::chrono::duration_cast<std::chrono::microseconds>(
                   end - start).count();
    });
}

void fnv1a_append_byte(uint64_t& hash, uint8_t value)
{
    hash ^= static_cast<uint64_t>(value);
    hash *= kFnvPrime;
}

template <class Integer>
void fnv1a_append_little_endian(uint64_t& hash, Integer value)
{
    static_assert(std::is_integral<Integer>::value, "integer hash fields only");
    using Unsigned = typename std::make_unsigned<Integer>::type;
    Unsigned encoded = static_cast<Unsigned>(value);
    for (size_t byte = 0u; byte < sizeof(Unsigned); ++byte) {
        fnv1a_append_byte(hash, static_cast<uint8_t>(encoded & Unsigned(0xffu)));
        encoded >>= 8u;
    }
}

SurfacePaintSparseStructuralIdentity identity_assuming_canonical(
    const SurfacePaintHierarchySnapshot& snapshot)
{
    // Two independent FNV states, unchanged field order and byte encoding.
    // Walk the shared blocks once; neither hash is synthesized from root hashes.
    SurfacePaintSparseStructuralIdentity identity;
    identity.visible_hash = identity.structure_hash = kFnvOffsetBasis;
    fnv1a_append_little_endian(identity.visible_hash, kSurfacePaintHierarchyHashVersion);
    fnv1a_append_little_endian(identity.visible_hash, snapshot.snapshot_version);
    fnv1a_append_byte(identity.visible_hash, static_cast<uint8_t>(snapshot.default_state));
    fnv1a_append_little_endian(identity.visible_hash, static_cast<uint64_t>(snapshot.nodes.size()));
    fnv1a_append_little_endian(identity.structure_hash, kSurfacePaintSparseStructuralHashVersion);
    fnv1a_append_little_endian(identity.structure_hash, snapshot.snapshot_version);
    fnv1a_append_little_endian(identity.structure_hash, static_cast<uint64_t>(snapshot.nodes.size()));
    for (const SurfacePaintHierarchyNodeSnapshot& node : snapshot.nodes) {
        fnv1a_append_little_endian(identity.visible_hash, node.key.facet_id);
        fnv1a_append_little_endian(identity.visible_hash, node.key.level);
        fnv1a_append_little_endian(identity.visible_hash, node.key.child_path);
        fnv1a_append_byte(identity.visible_hash, static_cast<uint8_t>(node.kind));
        fnv1a_append_byte(identity.visible_hash, static_cast<uint8_t>(node.state));
        fnv1a_append_byte(identity.visible_hash, static_cast<uint8_t>(node.subdivision));
        fnv1a_append_little_endian(identity.structure_hash, node.key.facet_id);
        fnv1a_append_little_endian(identity.structure_hash, node.key.level);
        fnv1a_append_little_endian(identity.structure_hash, node.key.child_path);
        fnv1a_append_byte(identity.structure_hash, static_cast<uint8_t>(node.kind));
        fnv1a_append_byte(identity.structure_hash, static_cast<uint8_t>(node.subdivision));
    }
    identity.explicit_node_count = static_cast<uint64_t>(snapshot.nodes.size());
    return identity;
}

bool revision_transition_is_valid(const SurfacePaintRevision& before,
                                  const SurfacePaintRevision& after)
{
    return before.mesh_revision == after.mesh_revision &&
           before.domain_revision == after.domain_revision &&
           before.commit_revision != std::numeric_limits<uint64_t>::max() &&
           after.commit_revision == before.commit_revision + 1u &&
           after.stroke_id >= before.stroke_id;
}

bool root_nodes_are_canonical(
    SurfacePaintState default_state,
    const SurfacePaintCellKey& root,
    const SurfacePaintHierarchyNodes& nodes)
{
    if (!surface_paint_cell_key_is_valid(root) || root.level != 0u)
        return false;
    if (nodes.empty())
        return true;
    if (nodes.front().key != root)
        return false;
    for (const SurfacePaintHierarchyNodeSnapshot& node : nodes) {
        if (!surface_paint_cell_is_ancestor(root, node.key))
            return false;
    }
    SurfacePaintHierarchySnapshot subtree;
    subtree.default_state = default_state;
    subtree.nodes = nodes;
    return surface_paint_hierarchy_snapshot_is_valid(subtree);
}

bool root_identity(
    SurfacePaintState default_state,
    const SurfacePaintHierarchyNodes& nodes,
    SurfacePaintSparseStructuralIdentity& out_identity)
{
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.default_state = default_state;
    snapshot.nodes = nodes;
    return surface_paint_sparse_structural_identity(snapshot, out_identity);
}

bool transaction_is_well_formed(
    const SurfacePaintSparseStructuralTransaction& transaction)
{
    if (transaction.transaction_version !=
            kSurfacePaintSparseStructuralTransactionVersion ||
        !surface_paint_hierarchy_state_is_valid(transaction.default_state) ||
        !revision_transition_is_valid(
            transaction.before_revision, transaction.after_revision) ||
        transaction.before_identity.identity_version !=
            kSurfacePaintSparseStructuralHashVersion ||
        transaction.after_identity.identity_version !=
            kSurfacePaintSparseStructuralHashVersion)
        return false;

    for (size_t index = 0u; index < transaction.replacements.size(); ++index) {
        const SurfacePaintSparseStructuralRootReplacement& replacement =
            transaction.replacements[index];
        if (!root_nodes_are_canonical(transaction.default_state,
                                      replacement.root,
                                      replacement.before_nodes) ||
            !root_nodes_are_canonical(transaction.default_state,
                                      replacement.root,
                                      replacement.after_nodes) ||
            replacement.before_nodes == replacement.after_nodes ||
            (index > 0u &&
             !(transaction.replacements[index - 1u].root < replacement.root)))
            return false;

        SurfacePaintSparseStructuralIdentity before_identity;
        SurfacePaintSparseStructuralIdentity after_identity;
        if (!root_identity(transaction.default_state,
                           replacement.before_nodes,
                           before_identity) ||
            !root_identity(transaction.default_state,
                           replacement.after_nodes,
                           after_identity) ||
            before_identity != replacement.before_identity ||
            after_identity != replacement.after_identity)
            return false;
    }

    if (transaction.replacements.empty())
        return transaction.before_identity == transaction.after_identity;
    return transaction.before_identity != transaction.after_identity;
}

bool history_transaction_metadata_is_valid(
    const SurfacePaintSparseStructuralTransaction& transaction,
    SurfacePaintState current_default_state, size_t node_budget) noexcept
{
    if (transaction.transaction_version !=
            kSurfacePaintSparseStructuralTransactionVersion ||
        transaction.default_state != current_default_state ||
        !surface_paint_hierarchy_state_is_valid(transaction.default_state) ||
        !revision_transition_is_valid(transaction.before_revision,
                                      transaction.after_revision) ||
        transaction.before_identity.identity_version !=
            kSurfacePaintSparseStructuralHashVersion ||
        transaction.after_identity.identity_version !=
            kSurfacePaintSparseStructuralHashVersion ||
        transaction.before_identity.explicit_node_count > node_budget ||
        transaction.after_identity.explicit_node_count > node_budget)
        return false;

    // This is deliberately only a scalar/header check. Validating every root
    // replacement would turn an O(1) history target probe into a replay-sized
    // operation and is already enforced when the transaction is published.
    return transaction.replacements.empty() ?
        transaction.before_identity == transaction.after_identity :
        transaction.before_identity != transaction.after_identity;
}

SurfacePaintSparseStructuralStoreStatus map_hierarchy_status(
    SurfacePaintHierarchyTransactionStatus status)
{
    switch (status) {
    case SurfacePaintHierarchyTransactionStatus::Success:
        return SurfacePaintSparseStructuralStoreStatus::Applied;
    case SurfacePaintHierarchyTransactionStatus::NoChange:
        return SurfacePaintSparseStructuralStoreStatus::NoChange;
    case SurfacePaintHierarchyTransactionStatus::InvalidInput:
    case SurfacePaintHierarchyTransactionStatus::IncompleteTouchedRoots:
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    case SurfacePaintHierarchyTransactionStatus::InvalidSnapshot:
        return SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot;
    case SurfacePaintHierarchyTransactionStatus::RevisionMismatch:
        return SurfacePaintSparseStructuralStoreStatus::RevisionMismatch;
    case SurfacePaintHierarchyTransactionStatus::LogicalHashMismatch:
        return SurfacePaintSparseStructuralStoreStatus::VisibleHashMismatch;
    case SurfacePaintHierarchyTransactionStatus::NodeBudgetExceeded:
        return SurfacePaintSparseStructuralStoreStatus::NodeBudgetExceeded;
    }
    return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
}

SurfacePaintSparseStructuralStoreStatus apply_sparse_root_replacements_linear(
    SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintSparseStructuralTransaction& transaction,
    bool forward,
    size_t node_budget)
{
    SurfacePaintHierarchyNodes merged;
    merged.reserve(std::min(node_budget, snapshot.nodes.size()));
    size_t source_index = 0u;
    const auto append_range = [&](auto first, auto last) {
        const size_t count = static_cast<size_t>(last - first);
        if (count > node_budget - merged.size())
            return false;
        merged.insert(merged.end(), first, last);
        return true;
    };

    for (const SurfacePaintSparseStructuralRootReplacement& replacement :
         transaction.replacements) {
        const auto& expected_nodes =
            forward ? replacement.before_nodes : replacement.after_nodes;
        const auto& target_nodes =
            forward ? replacement.after_nodes : replacement.before_nodes;
        const uint32_t facet_id = replacement.root.facet_id;
        const size_t untouched_begin = source_index;
        while (source_index < snapshot.nodes.size() &&
               snapshot.nodes[source_index].key.facet_id < facet_id)
            ++source_index;
        if (!append_range(snapshot.nodes.begin() + untouched_begin,
                          snapshot.nodes.begin() + source_index))
            return SurfacePaintSparseStructuralStoreStatus::NodeBudgetExceeded;

        const size_t group_begin = source_index;
        while (source_index < snapshot.nodes.size() &&
               snapshot.nodes[source_index].key.facet_id == facet_id)
            ++source_index;
        const size_t group_size = source_index - group_begin;
        if (group_size != expected_nodes.size() ||
            !std::equal(snapshot.nodes.begin() + group_begin,
                        snapshot.nodes.begin() + source_index,
                        expected_nodes.begin()))
            return SurfacePaintSparseStructuralStoreStatus::RootSourceMismatch;
        if (!append_range(target_nodes.begin(), target_nodes.end()))
            return SurfacePaintSparseStructuralStoreStatus::NodeBudgetExceeded;
    }
    if (!append_range(snapshot.nodes.begin() + source_index,
                      snapshot.nodes.end()))
        return SurfacePaintSparseStructuralStoreStatus::NodeBudgetExceeded;
    snapshot.nodes = std::move(merged);
    return SurfacePaintSparseStructuralStoreStatus::Applied;
}

SurfacePaintSparseStructuralStoreStatus compare_identity(
    const SurfacePaintSparseStructuralIdentity& actual,
    const SurfacePaintSparseStructuralIdentity& expected)
{
    if (actual.identity_version != expected.identity_version ||
        actual.visible_hash != expected.visible_hash)
        return SurfacePaintSparseStructuralStoreStatus::VisibleHashMismatch;
    if (actual.structure_hash != expected.structure_hash ||
        actual.explicit_node_count != expected.explicit_node_count)
        return SurfacePaintSparseStructuralStoreStatus::StructureHashMismatch;
    return SurfacePaintSparseStructuralStoreStatus::Applied;
}

void reverse_payload(SurfacePaintSparseStructuralTransaction& transaction)
{
    std::swap(transaction.before_identity, transaction.after_identity);
    for (SurfacePaintSparseStructuralRootReplacement& replacement :
         transaction.replacements) {
        std::swap(replacement.before_nodes, replacement.after_nodes);
        std::swap(replacement.before_identity, replacement.after_identity);
    }
}

} // namespace

bool SurfacePaintSparseStructuralIdentity::operator==(
    const SurfacePaintSparseStructuralIdentity& other) const
{
    return identity_version == other.identity_version &&
           visible_hash == other.visible_hash &&
           structure_hash == other.structure_hash &&
           explicit_node_count == other.explicit_node_count;
}

bool SurfacePaintSparseStructuralRootReplacement::operator==(
    const SurfacePaintSparseStructuralRootReplacement& other) const
{
    return root == other.root && before_nodes == other.before_nodes &&
           after_nodes == other.after_nodes &&
           before_identity == other.before_identity &&
           after_identity == other.after_identity;
}

bool SurfacePaintSparseStructuralTransaction::operator==(
    const SurfacePaintSparseStructuralTransaction& other) const
{
    return transaction_version == other.transaction_version &&
           before_revision == other.before_revision &&
           after_revision == other.after_revision &&
           default_state == other.default_state &&
           before_identity == other.before_identity &&
           after_identity == other.after_identity &&
           replacements == other.replacements;
}

bool SurfacePaintSparseStructuralIdentityBuilder::begin(
    SurfacePaintState default_state, uint64_t explicit_node_count) noexcept
{
    *this = SurfacePaintSparseStructuralIdentityBuilder{};
    if (!surface_paint_hierarchy_state_is_valid(default_state))
        return false;
    m_identity.identity_version = kSurfacePaintSparseStructuralHashVersion;
    m_identity.visible_hash = m_identity.structure_hash = kFnvOffsetBasis;
    m_identity.explicit_node_count = explicit_node_count;
    fnv1a_append_little_endian(
        m_identity.visible_hash, kSurfacePaintHierarchyHashVersion);
    fnv1a_append_little_endian(
        m_identity.visible_hash, kSurfacePaintHierarchySnapshotVersion);
    fnv1a_append_byte(
        m_identity.visible_hash, static_cast<uint8_t>(default_state));
    fnv1a_append_little_endian(
        m_identity.visible_hash, explicit_node_count);
    fnv1a_append_little_endian(
        m_identity.structure_hash, kSurfacePaintSparseStructuralHashVersion);
    fnv1a_append_little_endian(
        m_identity.structure_hash, kSurfacePaintHierarchySnapshotVersion);
    fnv1a_append_little_endian(
        m_identity.structure_hash, explicit_node_count);
    m_expected_node_count = explicit_node_count;
    m_started = true;
    return true;
}

bool SurfacePaintSparseStructuralIdentityBuilder::append(
    const SurfacePaintHierarchyNodeSnapshot& node) noexcept
{
    const bool uniform =
        node.kind == SurfacePaintHierarchyNodeKind::Uniform;
    const bool mixed = node.kind == SurfacePaintHierarchyNodeKind::Mixed;
    if (!m_started || m_failed ||
        m_appended_node_count >= m_expected_node_count ||
        !surface_paint_cell_key_is_valid(node.key) ||
        (m_has_last_key && !(m_last_key < node.key)) ||
        (!uniform && !mixed) ||
        (uniform && (node.subdivision != SurfacePaintSubdivision::Red || !surface_paint_hierarchy_state_is_valid(node.state))) ||
        (mixed && (!surface_paint_subdivision_is_valid(node.subdivision) || node.state != SurfacePaintState::Invalid))) {
        m_failed = true;
        return false;
    }

    fnv1a_append_little_endian(m_identity.visible_hash, node.key.facet_id);
    fnv1a_append_little_endian(m_identity.visible_hash, node.key.level);
    // Preserve the full eight-byte path field and both existing domains.
    const bool short_child_path = node.key.child_path <= uint64_t(UINT16_MAX);
    const bool word_child_path = node.key.child_path <= uint64_t(UINT32_MAX);
    if (short_child_path) {
        fnv1a_append_little_endian(m_identity.visible_hash, uint16_t(node.key.child_path));
        m_identity.visible_hash *= 0xdc966432edf1c639ULL; // Six zero bytes.
    } else if (word_child_path) {
        fnv1a_append_little_endian(m_identity.visible_hash, uint32_t(node.key.child_path));
        m_identity.visible_hash *= 0x9ffaac085635bc91ULL; // Four zero bytes.
    } else {
        fnv1a_append_little_endian(m_identity.visible_hash, node.key.child_path);
    }
    fnv1a_append_byte(m_identity.visible_hash,
                      static_cast<uint8_t>(node.kind));
    fnv1a_append_byte(m_identity.visible_hash,
                      static_cast<uint8_t>(node.state));
    fnv1a_append_byte(m_identity.visible_hash, static_cast<uint8_t>(node.subdivision));
    fnv1a_append_little_endian(m_identity.structure_hash,
                               node.key.facet_id);
    fnv1a_append_little_endian(m_identity.structure_hash, node.key.level);
    if (short_child_path) {
        fnv1a_append_little_endian(m_identity.structure_hash, uint16_t(node.key.child_path));
        m_identity.structure_hash *= 0xdc966432edf1c639ULL;
    } else if (word_child_path) {
        fnv1a_append_little_endian(m_identity.structure_hash, uint32_t(node.key.child_path));
        m_identity.structure_hash *= 0x9ffaac085635bc91ULL; // Four zero bytes.
    } else {
        fnv1a_append_little_endian(m_identity.structure_hash, node.key.child_path);
    }
    fnv1a_append_byte(m_identity.structure_hash,
                      static_cast<uint8_t>(node.kind));
    fnv1a_append_byte(m_identity.structure_hash, static_cast<uint8_t>(node.subdivision));
    m_last_key = node.key;
    m_has_last_key = true;
    ++m_appended_node_count;
    return true;
}

bool SurfacePaintSparseStructuralIdentityBuilder::finish(
    SurfacePaintSparseStructuralIdentity& out_identity) noexcept
{
    if (!m_started || m_failed ||
        m_appended_node_count != m_expected_node_count)
        return false;
    out_identity = m_identity;
    m_started = false;
    return true;
}

const char* surface_paint_sparse_structural_store_status_name(
    SurfacePaintSparseStructuralStoreStatus status)
{
    switch (status) {
    case SurfacePaintSparseStructuralStoreStatus::Applied: return "applied";
    case SurfacePaintSparseStructuralStoreStatus::NoChange: return "no_change";
    case SurfacePaintSparseStructuralStoreStatus::Cancelled: return "cancelled";
    case SurfacePaintSparseStructuralStoreStatus::InvalidInput: return "invalid_input";
    case SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot: return "invalid_snapshot";
    case SurfacePaintSparseStructuralStoreStatus::RevisionMismatch: return "revision_mismatch";
    case SurfacePaintSparseStructuralStoreStatus::VisibleHashMismatch: return "visible_hash_mismatch";
    case SurfacePaintSparseStructuralStoreStatus::StructureHashMismatch: return "structure_hash_mismatch";
    case SurfacePaintSparseStructuralStoreStatus::RootSourceMismatch: return "root_source_mismatch";
    case SurfacePaintSparseStructuralStoreStatus::NodeBudgetExceeded: return "node_budget_exceeded";
    case SurfacePaintSparseStructuralStoreStatus::CandidateNotReady: return "candidate_not_ready";
    case SurfacePaintSparseStructuralStoreStatus::NoUndo: return "no_undo";
    case SurfacePaintSparseStructuralStoreStatus::NoRedo: return "no_redo";
    }
    return "unknown";
}

bool surface_paint_sparse_structural_identity(
    const SurfacePaintHierarchySnapshot& snapshot,
    SurfacePaintSparseStructuralIdentity& out_identity)
{
    if (!surface_paint_hierarchy_snapshot_is_valid(snapshot))
        return false;
    out_identity = identity_assuming_canonical(snapshot);
    return true;
}

bool SurfacePaintSparseStructuralSnapshotReceipt::validate(
    const SurfacePaintHierarchySnapshot& snapshot,
    SurfacePaintSparseStructuralSnapshotReceipt& out_receipt)
{
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    if (!surface_paint_sparse_structural_identity(snapshot, receipt.m_identity))
        return false;
    // Snapshot copy retains immutable node blocks. Subsequent mutation of the
    // caller's container detaches its directory/blocks before writing.
    receipt.m_snapshot = surface_paint_host_shared<const SurfacePaintHierarchySnapshot>(snapshot);
    SurfacePaintSparseHierarchy hierarchy(snapshot.default_state);
    if (!surface_paint_hierarchy_from_canonical_snapshot(*receipt.m_snapshot, hierarchy))
        return false;
    receipt.m_hierarchy = surface_paint_host_shared<const SurfacePaintSparseHierarchy>(std::move(hierarchy));
    out_receipt = std::move(receipt);
    return true;
}

bool SurfacePaintSparseStructuralSnapshotBuilder::begin(
    SurfacePaintState default_state, uint64_t explicit_node_count) noexcept
{
    *this = SurfacePaintSparseStructuralSnapshotBuilder{};
    if (!m_identity.begin(default_state, explicit_node_count)) return false;
    m_snapshot.default_state = default_state;
    m_started = true;
    return true;
}

bool SurfacePaintSparseStructuralSnapshotBuilder::finish_root()
{
    if (!m_have_root) return true;
    return surface_paint_hierarchy_facet_grammar_is_valid(m_snapshot.nodes.begin() + m_root_begin,
                                                       m_snapshot.nodes.end());
}

bool SurfacePaintSparseStructuralSnapshotBuilder::append(
    const SurfacePaintHierarchyNodeSnapshot& node)
{
    if (!m_started || m_failed) return false;
    if (m_have_root && node.key.facet_id != m_facet) {
        if (!finish_root()) { m_failed = true; return false; }
        m_have_root = false;
    }
    if (!m_have_root) {
        m_root_begin = m_snapshot.nodes.size(); m_facet = node.key.facet_id;
        m_have_root = true;
    }
    if (node.key.level > kSurfacePaintMaxLevel ||
        (node.kind == SurfacePaintHierarchyNodeKind::Uniform &&
            node.key.level == 0u && node.state == m_snapshot.default_state) ||
        (node.kind == SurfacePaintHierarchyNodeKind::Mixed &&
            node.key.level >= kSurfacePaintMaxLevel) || !m_identity.append(node)) {
        m_failed = true; return false;
    }
    if (m_snapshot.nodes.size() != m_root_begin &&
        m_snapshot.nodes[m_root_begin].kind == SurfacePaintHierarchyNodeKind::Uniform) {
        m_failed = true; return false;
    }
    try { m_snapshot.nodes.push_back(node); }
    catch (...) { m_failed = true; throw; }
    return true;
}

bool SurfacePaintSparseStructuralSnapshotBuilder::finish(
    SurfacePaintSparseStructuralSnapshotReceipt& out_receipt)
{
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    if (!m_started || m_failed || !finish_root() || !m_identity.finish(receipt.m_identity)) {
        m_failed = true; return false;
    }
    receipt.m_snapshot = surface_paint_host_shared<const SurfacePaintHierarchySnapshot>(std::move(m_snapshot));
    SurfacePaintSparseHierarchy hierarchy(receipt.m_snapshot->default_state);
    if (!surface_paint_hierarchy_from_canonical_snapshot(*receipt.m_snapshot, hierarchy)) {
        m_failed = true; return false;
    }
    receipt.m_hierarchy = surface_paint_host_shared<const SurfacePaintSparseHierarchy>(std::move(hierarchy));
    m_started = false;
    out_receipt = std::move(receipt);
    return true;
}

bool SurfacePaintSparseStructuralCompletedRoots::prepare(
    const SurfacePaintSparseStructuralSnapshotReceipt& before,
    const SurfacePaintHierarchySnapshot& completed_snapshot,
    const std::vector<SurfacePaintCellKey>& roots,
    SurfacePaintSparseStructuralCompletedRoots& out)
{
    if (!before.valid() || before.snapshot().default_state != completed_snapshot.default_state ||
        !surface_paint_hierarchy_snapshot_is_valid(completed_snapshot)) return false;
    if (!std::is_sorted(roots.begin(), roots.end()) ||
        std::adjacent_find(roots.begin(), roots.end()) != roots.end() ||
        std::any_of(roots.begin(), roots.end(), [](const auto& root) {
            return !surface_paint_cell_key_is_valid(root) || root.level != 0u;
        })) return false;
    auto payload = surface_paint_host_shared<Payload>();
    payload->source = before.m_hierarchy;
    payload->source_identity = before.identity();
    payload->completed_roots.assign(roots.begin(), roots.end());
    payload->replacements.reserve(roots.size());
    auto after_node = completed_snapshot.nodes.begin();
    const auto after_end = completed_snapshot.nodes.end();
    auto before_node = before.snapshot().nodes.begin();
    const auto before_end = before.snapshot().nodes.end();
    for (const auto& root : roots) {
        if (after_node != after_end && after_node->key.facet_id < root.facet_id) return false;
        const auto after_begin = after_node;
        while (after_node != after_end && after_node->key.facet_id == root.facet_id) ++after_node;
        before_node = std::lower_bound(before_node, before_end, root.facet_id,
            [](const auto& node, uint32_t facet) { return node.key.facet_id < facet; });
        const auto before_begin = before_node;
        while (before_node != before_end && before_node->key.facet_id == root.facet_id) ++before_node;
        if (before_node - before_begin == after_node - after_begin &&
            std::equal(before_begin, before_node, after_begin)) continue;
        SurfacePaintSparseStructuralRootReplacement replacement;
        replacement.root = root;
        replacement.before_nodes.assign(before_begin, before_node);
        replacement.after_nodes.assign(after_begin, after_node);
        SurfacePaintHierarchySnapshot subtree;
        subtree.default_state = completed_snapshot.default_state;
        subtree.nodes = replacement.before_nodes;
        replacement.before_identity = identity_assuming_canonical(subtree);
        subtree.nodes = replacement.after_nodes;
        replacement.after_identity = identity_assuming_canonical(subtree);
        payload->replacements.emplace_back(std::move(replacement));
    }
    if (after_node != after_end) return false;
    SurfacePaintSparseStructuralCompletedRoots result;
    result.m_payload = std::move(payload);
    out = std::move(result);
    return true;
}

SurfacePaintSparseStructuralSnapshotReceipt SurfacePaintSparseStructuralStore::snapshot_receipt() const
{
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    if (!m_hierarchy || m_node_budget == 0u) return receipt;
    receipt.m_snapshot = surface_paint_host_shared<const SurfacePaintHierarchySnapshot>(
        m_hierarchy->snapshot_assuming_canonical());
    receipt.m_hierarchy = m_hierarchy;
    receipt.m_identity = identity();
    return receipt;
}

SurfacePaintSparseStructuralIdentity surface_paint_sparse_structural_identity(
    const SurfacePaintSparseHierarchy& hierarchy)
{
    SurfacePaintSparseStructuralIdentity result;
    const bool valid =
        surface_paint_sparse_structural_identity(hierarchy.snapshot(), result);
    (void) valid;
    return result;
}

static SurfacePaintSparseStructuralStoreStatus
surface_paint_build_sparse_structural_transaction_impl(
    const SurfacePaintHierarchySnapshot& before_snapshot,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    const SurfacePaintSparseStructuralIdentity& before_identity,
    const SurfacePaintSparseStructuralIdentity& after_identity,
    uint64_t before_hash,
    uint64_t after_hash,
    const SurfacePaintRevision& before_revision,
    const SurfacePaintRevision& after_revision,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    bool assume_confined,
    SurfacePaintSparseStructuralTransaction& out_transaction)
{
    SurfacePaintHierarchyTransaction base;
    const SurfacePaintHierarchyTransactionStatus base_status =
        surface_paint_build_hierarchy_transaction_verified(
            before_snapshot, after_snapshot, before_hash, after_hash,
            before_revision, after_revision, touched_roots, assume_confined,
            base);
    if (base_status != SurfacePaintHierarchyTransactionStatus::Success &&
        base_status != SurfacePaintHierarchyTransactionStatus::NoChange)
        return map_hierarchy_status(base_status);

    SurfacePaintSparseStructuralTransaction transaction;
    transaction.before_revision = before_revision;
    transaction.after_revision = after_revision;
    transaction.default_state = before_snapshot.default_state;
    transaction.before_identity = before_identity;
    transaction.after_identity = after_identity;

    transaction.replacements.reserve(base.replacements.size());
    for (const SurfacePaintHierarchyRootReplacement& source : base.replacements) {
        SurfacePaintSparseStructuralRootReplacement target;
        target.root = source.root;
        target.before_nodes = source.before_nodes;
        target.after_nodes = source.after_nodes;
        if (!root_identity(transaction.default_state,
                           target.before_nodes,
                           target.before_identity) ||
            !root_identity(transaction.default_state,
                           target.after_nodes,
                           target.after_identity))
            return SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot;
        transaction.replacements.push_back(std::move(target));
    }
    if (!transaction_is_well_formed(transaction))
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;

    out_transaction = std::move(transaction);
    return base_status == SurfacePaintHierarchyTransactionStatus::NoChange ?
        SurfacePaintSparseStructuralStoreStatus::NoChange :
        SurfacePaintSparseStructuralStoreStatus::Applied;
}

SurfacePaintSparseStructuralStoreStatus surface_paint_build_sparse_structural_transaction(
    const SurfacePaintHierarchySnapshot& before_snapshot,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    const SurfacePaintRevision& before_revision,
    const SurfacePaintRevision& after_revision,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    SurfacePaintSparseStructuralTransaction& out_transaction)
{
    SurfacePaintSparseStructuralIdentity before_identity;
    SurfacePaintSparseStructuralIdentity after_identity;
    if (!surface_paint_sparse_structural_identity(
            before_snapshot, before_identity) ||
        !surface_paint_sparse_structural_identity(
            after_snapshot, after_identity))
        return SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot;
    return surface_paint_build_sparse_structural_transaction_impl(
        before_snapshot, after_snapshot, before_identity, after_identity,
        surface_paint_hierarchy_snapshot_logical_hash(before_snapshot),
        surface_paint_hierarchy_snapshot_logical_hash(after_snapshot),
        before_revision, after_revision, touched_roots, false,
        out_transaction);
}

SurfacePaintSparseStructuralStoreStatus
surface_paint_build_sparse_structural_transaction_verified(
    const SurfacePaintHierarchySnapshot& before_snapshot,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    const SurfacePaintSparseStructuralIdentity& before_identity,
    const SurfacePaintSparseStructuralIdentity& after_identity,
    uint64_t before_hash,
    uint64_t after_hash,
    const SurfacePaintRevision& before_revision,
    const SurfacePaintRevision& after_revision,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    bool assume_confined,
    SurfacePaintSparseStructuralTransaction& out_transaction)
{
    return surface_paint_build_sparse_structural_transaction_impl(
        before_snapshot, after_snapshot, before_identity, after_identity,
        before_hash, after_hash, before_revision, after_revision,
        touched_roots, assume_confined, out_transaction);
}

SurfacePaintSparseStructuralStoreStatus surface_paint_apply_sparse_structural_transaction(
    SurfacePaintSparseHierarchy& hierarchy,
    SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralTransaction& transaction,
    SurfacePaintSparseStructuralDirection direction,
    size_t node_budget)
{
    if ((direction != SurfacePaintSparseStructuralDirection::Forward &&
         direction != SurfacePaintSparseStructuralDirection::Reverse) ||
        node_budget == 0u || !transaction_is_well_formed(transaction))
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;

    const bool forward = direction == SurfacePaintSparseStructuralDirection::Forward;
    const SurfacePaintRevision& expected_revision =
        forward ? transaction.before_revision : transaction.after_revision;
    const SurfacePaintRevision& target_revision =
        forward ? transaction.after_revision : transaction.before_revision;
    const SurfacePaintSparseStructuralIdentity& expected_identity =
        forward ? transaction.before_identity : transaction.after_identity;
    const SurfacePaintSparseStructuralIdentity& target_identity =
        forward ? transaction.after_identity : transaction.before_identity;
    if (revision != expected_revision)
        return SurfacePaintSparseStructuralStoreStatus::RevisionMismatch;

    const auto live_identity_start = std::chrono::steady_clock::now();
    const SurfacePaintSparseStructuralIdentity live_identity =
        surface_paint_sparse_structural_identity(hierarchy);
    log_elapsed_us("gpu_paint_commit_stage_store_apply_live_identity",
                   live_identity_start);
    const SurfacePaintSparseStructuralStoreStatus identity_status =
        compare_identity(live_identity, expected_identity);
    if (identity_status != SurfacePaintSparseStructuralStoreStatus::Applied)
        return identity_status;

    if (transaction.replacements.empty())
        return SurfacePaintSparseStructuralStoreStatus::NoChange;

    const auto apply_transaction_start = std::chrono::steady_clock::now();
    const auto live_snapshot_start = std::chrono::steady_clock::now();
    SurfacePaintHierarchySnapshot candidate_snapshot =
        hierarchy.snapshot_assuming_canonical();
    log_elapsed_us("gpu_paint_commit_stage_store_apply_live_snapshot",
                   live_snapshot_start);

    const SurfacePaintSparseStructuralStoreStatus merge_status =
        apply_sparse_root_replacements_linear(candidate_snapshot, transaction,
                                              forward, node_budget);
    if (merge_status != SurfacePaintSparseStructuralStoreStatus::Applied)
        return merge_status;

    const auto candidate_identity_start = std::chrono::steady_clock::now();
    SurfacePaintSparseStructuralIdentity candidate_identity;
    if (!surface_paint_sparse_structural_identity(candidate_snapshot,
                                                  candidate_identity))
        return SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot;
    log_elapsed_us("gpu_paint_commit_stage_store_apply_candidate_identity",
                   candidate_identity_start);
    const SurfacePaintSparseStructuralStoreStatus target_status =
        compare_identity(candidate_identity, target_identity);
    if (target_status != SurfacePaintSparseStructuralStoreStatus::Applied)
        return target_status;

    SurfacePaintSparseHierarchy candidate(candidate_snapshot.default_state);
    if (!surface_paint_hierarchy_from_canonical_snapshot(candidate_snapshot,
                                                         candidate))
        return SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot;
    log_elapsed_us("gpu_paint_commit_stage_store_apply_transaction",
                   apply_transaction_start);
    hierarchy = std::move(candidate);
    revision = target_revision;
    return SurfacePaintSparseStructuralStoreStatus::Applied;
}

void SurfacePaintSparseStructuralCandidate::clear()
{
    m_ready = false;
    m_revision = SurfacePaintRevision {};
    m_identity = SurfacePaintSparseStructuralIdentity {};
    m_hierarchy.reset();
    m_transaction = SurfacePaintSparseStructuralTransaction {};
    m_verified_transaction.reset();
    m_verified_source_hierarchy.reset();
}

SurfacePaintSparseStructuralStoreStatus SurfacePaintSparseStructuralStore::build(
    const SurfacePaintRevision& revision,
    size_t node_budget,
    const SurfacePaintSparseHierarchy& hierarchy,
    SurfacePaintSparseStructuralStore& out_store)
{
    if (node_budget == 0u)
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    const SurfacePaintSparseStructuralIdentity initial_identity =
        surface_paint_sparse_structural_identity(hierarchy);
    if (initial_identity.explicit_node_count > node_budget)
        return SurfacePaintSparseStructuralStoreStatus::NodeBudgetExceeded;

    // Configuration belongs to the Store owner. Rebuilding the committed
    // value must not silently restore the default history horizon.
    SurfacePaintSparseStructuralStore candidate(out_store.m_history_horizon);
    candidate.m_revision = revision;
    candidate.m_node_budget = node_budget;
    SurfacePaintSparseHierarchy compact(hierarchy.default_state());
    if (!compact.replace_from_canonical_snapshot(hierarchy.snapshot()))
        return SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot;
    candidate.m_hierarchy =
        surface_paint_host_shared<const SurfacePaintSparseHierarchy>(std::move(compact));
    candidate.m_cached_identity = initial_identity;
    candidate.m_identity_cache_valid = true;
    out_store = std::move(candidate);
    return SurfacePaintSparseStructuralStoreStatus::Applied;
}

SurfacePaintSparseStructuralStoreStatus
SurfacePaintSparseStructuralStore::build_shared_verified(
    const SurfacePaintRevision& revision, size_t node_budget,
    std::shared_ptr<const SurfacePaintSparseHierarchy> hierarchy,
    const SurfacePaintSparseStructuralIdentity& verified_identity,
    SurfacePaintSparseStructuralStore& out_store)
{
    if (hierarchy == nullptr || node_budget == 0u ||
        verified_identity.identity_version !=
            kSurfacePaintSparseStructuralHashVersion ||
        verified_identity.explicit_node_count > node_budget)
        return hierarchy != nullptr &&
                verified_identity.explicit_node_count > node_budget ?
            SurfacePaintSparseStructuralStoreStatus::NodeBudgetExceeded :
            SurfacePaintSparseStructuralStoreStatus::InvalidInput;

    // The persistence decoder has already run the full canonical snapshot and
    // identity proof. Keep the production path O(1) here, while the opt-in
    // diagnostic mode can independently catch a violated trusted-call seam.
    if (sparse_structural_full_verify_enabled() &&
        surface_paint_sparse_structural_identity(*hierarchy) !=
            verified_identity)
        return SurfacePaintSparseStructuralStoreStatus::VisibleHashMismatch;

    SurfacePaintSparseStructuralStore candidate(out_store.m_history_horizon);
    candidate.m_revision = revision;
    candidate.m_node_budget = node_budget;
    candidate.m_hierarchy = std::move(hierarchy);
    candidate.m_cached_identity = verified_identity;
    candidate.m_identity_cache_valid = true;
    out_store = std::move(candidate);
    return SurfacePaintSparseStructuralStoreStatus::Applied;
}

SurfacePaintSparseStructuralIdentity SurfacePaintSparseStructuralStore::identity() const
{
    if (!m_identity_cache_valid) {
        m_cached_identity =
            surface_paint_sparse_structural_identity(*m_hierarchy);
        m_identity_cache_valid = true;
    }
    return m_cached_identity;
}

SurfacePaintSparseStructuralStore
SurfacePaintSparseStructuralStore::current_value_without_history() const
{
    SurfacePaintSparseStructuralStore result(m_history_horizon);
    result.m_revision = m_revision;
    result.m_node_budget = m_node_budget;
    result.m_hierarchy = m_hierarchy;
    result.m_cached_identity = m_cached_identity;
    result.m_identity_cache_valid = m_identity_cache_valid;
    result.m_history.clear();
    result.m_history_cursor = 0u;
    return result;
}

SurfacePaintSparseStructuralStoreStatus
SurfacePaintSparseStructuralStore::probe_history_targets(
    SurfacePaintSparseStructuralHistoryProbe& out_probe) const noexcept
{
    if (m_hierarchy == nullptr || m_node_budget == 0u ||
        !m_identity_cache_valid ||
        m_cached_identity.identity_version !=
            kSurfacePaintSparseStructuralHashVersion ||
        m_history_cursor > m_history.size() ||
        m_history.size() > m_history_horizon)
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    if (m_cached_identity.explicit_node_count !=
        m_hierarchy->explicit_node_count())
        return SurfacePaintSparseStructuralStoreStatus::StructureHashMismatch;

    SurfacePaintSparseStructuralHistoryProbe probe;
    probe.history_horizon = m_history_horizon;
    probe.history_size = m_history.size();
    probe.history_cursor = m_history_cursor;
    probe.current.available = true;
    probe.current.logical_revision = m_revision;
    probe.current.identity = m_cached_identity;

    const auto fill_target =
        [&](const std::shared_ptr<const SurfacePaintSparseStructuralTransaction>&
                transaction_owner,
            bool reverse,
            SurfacePaintSparseStructuralHistoryTarget& target) {
            if (transaction_owner == nullptr)
                return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
            const SurfacePaintSparseStructuralTransaction& transaction =
                *transaction_owner;
            if (!history_transaction_metadata_is_valid(
                    transaction, m_hierarchy->default_state(), m_node_budget))
                return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
            if (transaction.before_revision.mesh_revision !=
                    m_revision.mesh_revision ||
                transaction.before_revision.domain_revision !=
                    m_revision.domain_revision)
                return SurfacePaintSparseStructuralStoreStatus::RevisionMismatch;

            const SurfacePaintSparseStructuralIdentity& expected_current =
                reverse ? transaction.after_identity :
                          transaction.before_identity;
            const SurfacePaintSparseStructuralStoreStatus identity_status =
                compare_identity(m_cached_identity, expected_current);
            if (identity_status !=
                SurfacePaintSparseStructuralStoreStatus::Applied)
                return identity_status;

            target.available = true;
            target.logical_revision = reverse ?
                transaction.before_revision : transaction.after_revision;
            target.identity = reverse ? transaction.before_identity :
                                        transaction.after_identity;
            return SurfacePaintSparseStructuralStoreStatus::Applied;
        };

    if (m_history_cursor != 0u) {
        const SurfacePaintSparseStructuralStoreStatus undo_status =
            fill_target(m_history[m_history_cursor - 1u], true, probe.undo);
        if (undo_status != SurfacePaintSparseStructuralStoreStatus::Applied)
            return undo_status;
    }
    if (m_history_cursor != m_history.size()) {
        const SurfacePaintSparseStructuralStoreStatus redo_status =
            fill_target(m_history[m_history_cursor], false, probe.redo);
        if (redo_status != SurfacePaintSparseStructuralStoreStatus::Applied)
            return redo_status;
    }

    static_assert(std::is_nothrow_copy_assignable<
                      SurfacePaintSparseStructuralHistoryProbe>::value,
                  "History target publication must remain failure-atomic");
    out_probe = probe;
    return SurfacePaintSparseStructuralStoreStatus::Applied;
}

SurfacePaintSparseStructuralStoreStatus SurfacePaintSparseStructuralStore::prepare(
    const SurfacePaintSparseStructuralTransaction& transaction,
    SurfacePaintSparseStructuralCandidate& out_candidate) const
{
    SurfacePaintSparseHierarchy candidate_hierarchy = *m_hierarchy;
    SurfacePaintRevision candidate_revision = m_revision;
    const SurfacePaintSparseStructuralStoreStatus status =
        surface_paint_apply_sparse_structural_transaction(
            candidate_hierarchy, candidate_revision, transaction,
            SurfacePaintSparseStructuralDirection::Forward, m_node_budget);
    if (status != SurfacePaintSparseStructuralStoreStatus::Applied)
        return status;

    SurfacePaintSparseStructuralCandidate candidate;
    candidate.m_ready = true;
    candidate.m_revision = candidate_revision;
    candidate.m_identity =
        surface_paint_sparse_structural_identity(candidate_hierarchy);
    candidate.m_hierarchy =
        surface_paint_host_shared<const SurfacePaintSparseHierarchy>(
            std::move(candidate_hierarchy));
    candidate.m_transaction = transaction;
    out_candidate = std::move(candidate);
    return SurfacePaintSparseStructuralStoreStatus::Applied;
}

SurfacePaintSparseStructuralStoreStatus SurfacePaintSparseStructuralStore::prepare_verified(
    const SurfacePaintSparseStructuralTransaction& transaction,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    SurfacePaintSparseStructuralCandidate& out_candidate) const
{
    if (!transaction_is_well_formed(transaction))
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    if (m_revision != transaction.before_revision)
        return SurfacePaintSparseStructuralStoreStatus::RevisionMismatch;
    if (sparse_structural_full_verify_enabled()) {
        const SurfacePaintSparseStructuralIdentity live_identity =
            surface_paint_sparse_structural_identity(*m_hierarchy);
        const SurfacePaintSparseStructuralStoreStatus identity_status =
            compare_identity(live_identity, transaction.before_identity);
        if (identity_status != SurfacePaintSparseStructuralStoreStatus::Applied)
            return identity_status;
    }
    if (!surface_paint_hierarchy_snapshot_is_valid(after_snapshot))
        return SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot;

    // The snapshot was validated above; the canonical bulk variant skips the
    // duplicate validation + round-trip inside surface_paint_hierarchy_
    // from_snapshot.
    SurfacePaintSparseHierarchy candidate;
    if (!surface_paint_hierarchy_from_canonical_snapshot(
            after_snapshot, candidate))
        return SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot;
    if (candidate.explicit_node_count() > m_node_budget)
        return SurfacePaintSparseStructuralStoreStatus::NodeBudgetExceeded;
    // Fast path: the caller verified the result identity against the exact
    // snapshot the hierarchy is copied from; re-deriving the full hierarchy
    // identity is redundant unless full Store verification is enabled.
    SurfacePaintSparseStructuralIdentity candidate_identity =
        transaction.after_identity;
    if (sparse_structural_full_verify_enabled()) {
        candidate_identity = surface_paint_sparse_structural_identity(candidate);
        const SurfacePaintSparseStructuralStoreStatus target_status =
            compare_identity(candidate_identity, transaction.after_identity);
        if (target_status != SurfacePaintSparseStructuralStoreStatus::Applied)
            return target_status;
    }

    SurfacePaintSparseStructuralCandidate out;
    out.m_ready = true;
    out.m_revision = transaction.after_revision;
    out.m_identity = candidate_identity;
    out.m_hierarchy =
        surface_paint_host_shared<const SurfacePaintSparseHierarchy>(
            std::move(candidate));
    out.m_transaction = transaction;
    out_candidate = std::move(out);
    return SurfacePaintSparseStructuralStoreStatus::Applied;
}

SurfacePaintSparseStructuralStoreStatus
SurfacePaintSparseStructuralStore::prepare_verified_shared(
    const SurfacePaintSparseStructuralTransaction& transaction,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    std::shared_ptr<const SurfacePaintSparseHierarchy> after_hierarchy,
    SurfacePaintSparseStructuralCandidate& out_candidate) const
{
    if (!transaction_is_well_formed(transaction) || after_hierarchy == nullptr)
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    if (m_revision != transaction.before_revision)
        return SurfacePaintSparseStructuralStoreStatus::RevisionMismatch;
    if (!surface_paint_hierarchy_snapshot_is_valid(after_snapshot) ||
        after_hierarchy->default_state() != after_snapshot.default_state ||
        after_hierarchy->explicit_node_count() != after_snapshot.nodes.size())
        return SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot;
    if (after_hierarchy->explicit_node_count() > m_node_budget)
        return SurfacePaintSparseStructuralStoreStatus::NodeBudgetExceeded;

    if (sparse_structural_full_verify_enabled()) {
        const SurfacePaintSparseStructuralIdentity live_identity =
            surface_paint_sparse_structural_identity(*m_hierarchy);
        const SurfacePaintSparseStructuralStoreStatus source_status =
            compare_identity(live_identity, transaction.before_identity);
        if (source_status != SurfacePaintSparseStructuralStoreStatus::Applied)
            return source_status;

        // Full verification is deliberately opt-in because exporting this map
        // duplicates the canonical snapshot already validated by the streaming
        // worker. Production trusts the snapshot/identity tuple and keeps the
        // publication boundary O(1) with respect to hierarchy construction.
        if (after_hierarchy->snapshot_assuming_canonical() != after_snapshot)
            return SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot;
        const SurfacePaintSparseStructuralIdentity candidate_identity =
            surface_paint_sparse_structural_identity(*after_hierarchy);
        const SurfacePaintSparseStructuralStoreStatus target_status =
            compare_identity(candidate_identity, transaction.after_identity);
        if (target_status != SurfacePaintSparseStructuralStoreStatus::Applied)
            return target_status;
    }

    SurfacePaintSparseStructuralCandidate out;
    out.m_ready = true;
    out.m_revision = transaction.after_revision;
    out.m_identity = transaction.after_identity;
    out.m_hierarchy = std::move(after_hierarchy);
    out.m_transaction = transaction;
    out_candidate = std::move(out);
    return SurfacePaintSparseStructuralStoreStatus::Applied;
}

SurfacePaintSparseStructuralStoreStatus SurfacePaintSparseStructuralStore::prepare_from_receipts(
    const SurfacePaintSparseStructuralSnapshotReceipt& before,
    const SurfacePaintSparseStructuralSnapshotReceipt& after,
    const SurfacePaintRevision& after_revision,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    SurfacePaintSparseStructuralTransaction& out_transaction,
    SurfacePaintSparseStructuralCandidate& out_candidate,
    const std::vector<SurfacePaintSparseStructuralCompletedRoots>* completed_roots) const
{
    using Status = SurfacePaintSparseStructuralStoreStatus;
    if (!before.valid() || !after.valid()) return Status::InvalidSnapshot;
    if (!revision_transition_is_valid(m_revision, after_revision)) return Status::RevisionMismatch;
    // Identity equality alone must not turn an arbitrary receipt into proof of
    // this Store's before payload. A Store copy retains the same immutable owner.
    if (before.m_hierarchy != m_hierarchy || before.identity() != identity())
        return Status::RootSourceMismatch;
    const auto& before_snapshot = before.snapshot();
    const auto& after_snapshot = after.snapshot();
    if (before_snapshot.default_state != after_snapshot.default_state ||
        before_snapshot.snapshot_version != after_snapshot.snapshot_version)
        return Status::InvalidSnapshot;
    if (after.identity().explicit_node_count > m_node_budget) return Status::NodeBudgetExceeded;

    auto roots = touched_roots;
    std::sort(roots.begin(), roots.end());
    if (std::adjacent_find(roots.begin(), roots.end()) != roots.end() ||
        std::any_of(roots.begin(), roots.end(), [](const auto& root) {
            return !surface_paint_cell_key_is_valid(root) || root.level != 0u;
        })) return Status::InvalidInput;
    SurfacePaintSparseStructuralTransaction transaction;
    transaction.before_revision = m_revision;
    transaction.after_revision = after_revision;
    transaction.default_state = before_snapshot.default_state;
    transaction.before_identity = before.identity();
    transaction.after_identity = after.identity();
    transaction.replacements.reserve(roots.size());

    SurfacePaintHostVector<const SurfacePaintSparseStructuralRootReplacement*> prepared_roots;
    SurfacePaintHostVector<SurfacePaintCellKey, SurfacePaintHostMemoryKind::Directory>
        prepared_completed_roots;
    const auto lookup_rejections = surface_paint_host_memory_thread_rejections();
    try {
        if (completed_roots) {
            for (const auto& batch : *completed_roots) {
                if (!batch.m_payload || batch.m_payload->source != m_hierarchy ||
                    batch.m_payload->source_identity != before.identity()) continue;
                prepared_completed_roots.insert(
                    prepared_completed_roots.end(),
                    batch.m_payload->completed_roots.begin(),
                    batch.m_payload->completed_roots.end());
                for (const auto& replacement : batch.m_payload->replacements)
                    prepared_roots.push_back(&replacement);
            }
            std::sort(prepared_completed_roots.begin(),
                      prepared_completed_roots.end());
            std::sort(prepared_roots.begin(), prepared_roots.end(), [](const auto* left, const auto* right) {
                return left->root < right->root;
            });
        }
    } catch (const std::bad_alloc&) {
        // Only the optional lookup failed. Exact root identity computation below
        // needs no lookup allocation and retains all mandatory Store admission.
        decltype(prepared_roots){}.swap(prepared_roots);
        decltype(prepared_completed_roots){}.swap(
            prepared_completed_roots);
        surface_paint_host_memory_thread_rejections() = lookup_rejections;
    }
    auto prepared_root = prepared_roots.begin();
    uint64_t reused_root_count = 0u, reused_node_count = 0u;
    bool bulk_root_receipt_used = false;

    // If every touched root was sealed after its last frozen height segment,
    // prove unchanged gaps through shared COW spans and consume the prepared
    // replacements directly. This avoids the whole before/after node merge.
    const bool completed_coverage_matches =
        completed_roots != nullptr &&
        prepared_completed_roots.size() == roots.size() &&
        std::equal(prepared_completed_roots.begin(),
                   prepared_completed_roots.end(), roots.begin());
    if (completed_coverage_matches) {
        auto before_node = before_snapshot.nodes.begin();
        auto after_node = after_snapshot.nodes.begin();
        const auto before_end = before_snapshot.nodes.end();
        const auto after_end = after_snapshot.nodes.end();
        prepared_root = prepared_roots.begin();
        bool exact_spans = true;
        for (const SurfacePaintCellKey& root : roots) {
            const auto before_begin = std::lower_bound(
                before_node, before_end, root.facet_id,
                [](const auto& node, uint32_t facet) {
                    return node.key.facet_id < facet;
                });
            const auto after_begin = std::lower_bound(
                after_node, after_end, root.facet_id,
                [](const auto& node, uint32_t facet) {
                    return node.key.facet_id < facet;
                });
            if (!before_snapshot.nodes.range_shares_sequence_with(
                    before_node, before_begin, after_node, after_begin)) {
                exact_spans = false;
                break;
            }
            const auto before_root_end = std::upper_bound(
                before_begin, before_end, root.facet_id,
                [](uint32_t facet, const auto& node) {
                    return facet < node.key.facet_id;
                });
            const auto after_root_end = std::upper_bound(
                after_begin, after_end, root.facet_id,
                [](uint32_t facet, const auto& node) {
                    return facet < node.key.facet_id;
                });
            if (prepared_root != prepared_roots.end() &&
                (*prepared_root)->root < root) {
                exact_spans = false;
                break;
            }
            const auto* cached =
                prepared_root != prepared_roots.end() &&
                        (*prepared_root)->root == root ?
                    *prepared_root : nullptr;
            if (cached) {
                if (!cached->before_nodes.shares_sequence_with(
                        before_begin, before_root_end) ||
                    !cached->after_nodes.shares_sequence_with(
                        after_begin, after_root_end)) {
                    exact_spans = false;
                    break;
                }
                transaction.replacements.emplace_back(*cached);
                ++prepared_root;
                ++reused_root_count;
                reused_node_count += cached->before_nodes.size() +
                    cached->after_nodes.size();
            } else if (!before_snapshot.nodes.range_shares_sequence_with(
                           before_begin, before_root_end,
                           after_begin, after_root_end)) {
                exact_spans = false;
                break;
            }
            before_node = before_root_end;
            after_node = after_root_end;
        }
        exact_spans = exact_spans &&
            prepared_root == prepared_roots.end() &&
            before_snapshot.nodes.range_shares_sequence_with(
                before_node, before_end, after_node, after_end);
        if (exact_spans)
            bulk_root_receipt_used = true;
        else {
            transaction.replacements.clear();
            reused_root_count = 0u;
            reused_node_count = 0u;
        }
    }

    if (!bulk_root_receipt_used) {
        // General fallback also proves arbitrary callers whose snapshots do
        // not retain the worker's exact immutable block spans.
        auto before_node = before_snapshot.nodes.begin();
        auto after_node = after_snapshot.nodes.begin();
        const auto before_end = before_snapshot.nodes.end();
        const auto after_end = after_snapshot.nodes.end();
        auto touched = roots.begin();
        prepared_root = prepared_roots.begin();
        while (before_node != before_end || after_node != after_end ||
               touched != roots.end()) {
            const uint64_t absent =
                uint64_t(std::numeric_limits<uint32_t>::max()) + 1u;
            const uint64_t facet = std::min({
                before_node != before_end ?
                    uint64_t(before_node->key.facet_id) : absent,
                after_node != after_end ?
                    uint64_t(after_node->key.facet_id) : absent,
                touched != roots.end() ?
                    uint64_t(touched->facet_id) : absent});
            const auto before_begin = before_node;
            const auto after_begin = after_node;
            while (before_node != before_end &&
                   before_node->key.facet_id == facet)
                ++before_node;
            while (after_node != after_end &&
                   after_node->key.facet_id == facet)
                ++after_node;
            const bool changed =
                before_node - before_begin != after_node - after_begin ||
                !std::equal(before_begin, before_node, after_begin);
            const bool declared =
                touched != roots.end() && touched->facet_id == facet;
            if (changed && !declared)
                return Status::RootSourceMismatch;
            if (changed) {
                while (prepared_root != prepared_roots.end() &&
                       (*prepared_root)->root < *touched)
                    ++prepared_root;
                const auto* cached =
                    prepared_root != prepared_roots.end() &&
                            (*prepared_root)->root == *touched ?
                        *prepared_root : nullptr;
                SurfacePaintSparseStructuralRootReplacement replacement;
                if (cached &&
                    cached->before_nodes.shares_sequence_with(
                        before_begin, before_node) &&
                    cached->after_nodes.shares_sequence_with(
                        after_begin, after_node)) {
                    replacement = *cached;
                    ++reused_root_count;
                    reused_node_count += replacement.before_nodes.size() +
                        replacement.after_nodes.size();
                } else {
                    replacement.root = *touched;
                    replacement.before_nodes.assign(
                        before_begin, before_node);
                    replacement.after_nodes.assign(
                        after_begin, after_node);
                    SurfacePaintHierarchySnapshot subtree;
                    subtree.snapshot_version =
                        before_snapshot.snapshot_version;
                    subtree.default_state = transaction.default_state;
                    subtree.nodes = replacement.before_nodes;
                    replacement.before_identity =
                        identity_assuming_canonical(subtree);
                    subtree.nodes = replacement.after_nodes;
                    replacement.after_identity =
                        identity_assuming_canonical(subtree);
                }
                transaction.replacements.emplace_back(
                    std::move(replacement));
            }
            if (declared)
                ++touched;
        }
    }
    if (completed_roots) PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_completed_root_prepare stroke_id="
            << after_revision.stroke_id
            << " result="
            << (bulk_root_receipt_used ? "bulk_consumed" : "consumed")
            << " reused_roots=" << reused_root_count
            << " reused_nodes=" << reused_node_count
            << " completed_coverage_matches="
            << (completed_coverage_matches ? 1 : 0)
            << " whole_snapshot_node_merge="
            << (bulk_root_receipt_used ? 0 : 1)
            << " proof=exact_shared_spans global_hash_format=unchanged";
    });
    if (transaction.replacements.empty()) {
        if (before.identity() != after.identity()) return Status::InvalidSnapshot;
        out_transaction = std::move(transaction);
        return Status::NoChange;
    }
    if (before.identity() == after.identity()) return Status::InvalidSnapshot;

    SurfacePaintSparseStructuralCandidate candidate;
    candidate.m_revision = after_revision;
    candidate.m_identity = after.identity();
    candidate.m_hierarchy = after.m_hierarchy;
    candidate.m_verified_source_hierarchy = m_hierarchy;
    // The public inspection copy and the proof have separate transaction
    // objects. Root payloads remain block-COW; external edits cannot mutate it.
    candidate.m_verified_transaction =
        surface_paint_host_shared<const SurfacePaintSparseStructuralTransaction>(transaction);
    candidate.m_ready = true;
    out_transaction = std::move(transaction);
    out_candidate = std::move(candidate);
    return Status::Applied;
}

SurfacePaintSparseStructuralStoreStatus SurfacePaintSparseStructuralStore::publish(
    SurfacePaintSparseStructuralCandidate& candidate)
{
    if (!candidate.m_ready ||
        candidate.m_candidate_version !=
            kSurfacePaintSparseStructuralCandidateVersion)
        return SurfacePaintSparseStructuralStoreStatus::CandidateNotReady;
    const bool has_receipt = candidate.m_verified_transaction != nullptr;
    const auto& transaction = has_receipt ? *candidate.m_verified_transaction : candidate.m_transaction;
    if ((!has_receipt || sparse_structural_full_verify_enabled()) && !transaction_is_well_formed(transaction))
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    if (m_revision != transaction.before_revision ||
        candidate.m_revision != transaction.after_revision)
        return SurfacePaintSparseStructuralStoreStatus::RevisionMismatch;

    SurfacePaintSparseStructuralStoreStatus status =
        SurfacePaintSparseStructuralStoreStatus::Applied;
    if (has_receipt && candidate.m_verified_source_hierarchy != m_hierarchy)
        return SurfacePaintSparseStructuralStoreStatus::RootSourceMismatch;
    if (has_receipt || sparse_structural_full_verify_enabled()) {
        status = compare_identity(identity(), transaction.before_identity);
        if (status != SurfacePaintSparseStructuralStoreStatus::Applied)
            return status;
    }
    status = compare_identity(candidate.m_identity,
                              transaction.after_identity);
    if (status != SurfacePaintSparseStructuralStoreStatus::Applied)
        return status;
    if (candidate.m_identity.explicit_node_count > m_node_budget)
        return SurfacePaintSparseStructuralStoreStatus::NodeBudgetExceeded;
    if (sparse_structural_full_verify_enabled()) {
        const SurfacePaintSparseStructuralIdentity actual_candidate_identity =
            surface_paint_sparse_structural_identity(*candidate.m_hierarchy);
        status = compare_identity(actual_candidate_identity, candidate.m_identity);
        if (status != SurfacePaintSparseStructuralStoreStatus::Applied)
            return status;
    }

    // Copy and mutate only immutable history owners before changing committed
    // state. Large root-replacement payloads are never recopied merely because
    // a later stroke prepares or dry-publishes another Store candidate.
    auto next_history = m_history;
    next_history.erase(next_history.begin() +
                           static_cast<std::ptrdiff_t>(m_history_cursor),
                       next_history.end());
    if (m_history_horizon == 0u) {
        next_history.clear();
    } else {
        // Make room before allocating the new immutable transaction. A full
        // retained vector therefore stays bounded at the configured horizon;
        // all allocation still precedes committed-state publication.
        if (next_history.size() >= m_history_horizon) {
            const size_t expired_count =
                next_history.size() - m_history_horizon + 1u;
            next_history.erase(
                next_history.begin(),
                next_history.begin() +
                    static_cast<std::ptrdiff_t>(expired_count));
        }
        // Reserve before consuming the candidate transaction. If allocation
        // fails, the candidate remains retryable; once the transaction is
        // moved into its shared owner, the final vector insertion is noexcept.
        next_history.reserve(next_history.size() + 1u);
        auto retained_transaction = candidate.m_verified_transaction;
        if (!retained_transaction)
            retained_transaction = surface_paint_host_shared<const SurfacePaintSparseStructuralTransaction>(
                std::move(candidate.m_transaction));
        next_history.emplace_back(std::move(retained_transaction));
    }
    const size_t next_cursor = next_history.size();

    m_hierarchy = std::move(candidate.m_hierarchy);
    m_revision = candidate.m_revision;
    m_history = std::move(next_history);
    m_history_cursor = next_cursor;
    // The candidate identity was validated against the exact moved hierarchy;
    // reuse it instead of recomputing the full O(nodes) identity.
    m_cached_identity = candidate.m_identity;
    m_identity_cache_valid = true;
    candidate.clear();
    return SurfacePaintSparseStructuralStoreStatus::Applied;
}

SurfacePaintSparseStructuralStoreStatus SurfacePaintSparseStructuralStore::cancel(
    SurfacePaintSparseStructuralCandidate& candidate) const
{
    if (!candidate.m_ready)
        return SurfacePaintSparseStructuralStoreStatus::CandidateNotReady;
    candidate.clear();
    return SurfacePaintSparseStructuralStoreStatus::Cancelled;
}

SurfacePaintSparseStructuralStoreStatus
SurfacePaintSparseStructuralStore::apply_history(bool reverse)
{
    if (m_history_cursor > m_history.size() ||
        m_history.size() > m_history_horizon)
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    if (reverse && m_history_cursor == 0u)
        return SurfacePaintSparseStructuralStoreStatus::NoUndo;
    if (!reverse && m_history_cursor == m_history.size())
        return SurfacePaintSparseStructuralStoreStatus::NoRedo;
    if (m_revision.commit_revision == std::numeric_limits<uint64_t>::max())
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;

    const size_t transaction_index =
        reverse ? m_history_cursor - 1u : m_history_cursor;
    if (m_history[transaction_index] == nullptr)
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    if (m_hierarchy == nullptr ||
        !history_transaction_metadata_is_valid(
            *m_history[transaction_index], m_hierarchy->default_state(),
            m_node_budget))
        return SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    // Undo/Redo needs one mutable replay value, but unrelated retained strokes
    // remain shared and are not deep-copied.
    SurfacePaintSparseStructuralTransaction replay =
        *m_history[transaction_index];
    if (reverse)
        reverse_payload(replay);

    replay.before_revision = m_revision;
    replay.after_revision = m_revision;
    ++replay.after_revision.commit_revision;
    SurfacePaintSparseHierarchy candidate_hierarchy = *m_hierarchy;
    SurfacePaintRevision candidate_revision = m_revision;
    const SurfacePaintSparseStructuralStoreStatus status =
        surface_paint_apply_sparse_structural_transaction(
            candidate_hierarchy, candidate_revision, replay,
            SurfacePaintSparseStructuralDirection::Forward, m_node_budget);
    if (status != SurfacePaintSparseStructuralStoreStatus::Applied)
        return status;

    m_hierarchy =
        surface_paint_host_shared<const SurfacePaintSparseHierarchy>(
            std::move(candidate_hierarchy));
    m_revision = candidate_revision;
    // Replay already verified this exact target identity before publication.
    // Retain it so current/adjacent history probes remain O(1) after any
    // Undo/Redo instead of triggering a whole-hierarchy identity scan.
    m_cached_identity = replay.after_identity;
    m_identity_cache_valid = true;
    if (reverse)
        --m_history_cursor;
    else
        ++m_history_cursor;
    return SurfacePaintSparseStructuralStoreStatus::Applied;
}

SurfacePaintSparseStructuralStoreStatus SurfacePaintSparseStructuralStore::undo()
{
    return apply_history(true);
}

SurfacePaintSparseStructuralStoreStatus SurfacePaintSparseStructuralStore::redo()
{
    return apply_history(false);
}

} // namespace Slic3r
