#include "SurfacePaintHierarchyJournalV2.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <type_traits>
#include <utility>

namespace Slic3r {

namespace {

constexpr uint64_t kWireHeaderBytes = 48u;
constexpr uint64_t kWireKeyBytes = 16u;
constexpr uint64_t kWireNodeValueBytes = 68u;
constexpr uint64_t kWireDeltaBytes = kWireKeyBytes + 2u * kWireNodeValueBytes;

bool zero_key(const SurfacePaintCellKey& key)
{
    return key == SurfacePaintCellKey{};
}

bool physical_proof_is_valid(const SurfacePaintHierarchyJournalV2PhysicalProof& proof)
{
    if (!proof.present)
        return proof.slot == kSurfacePaintHierarchyJournalV2InvalidSlot &&
               proof.generation == 0u && proof.expected_generation == 0u;
    return proof.slot != kSurfacePaintHierarchyJournalV2InvalidSlot &&
           proof.generation != 0u && proof.expected_generation != 0u;
}

bool checked_wire_size(uint64_t delta_count, uint64_t& out_size)
{
    if (delta_count >
        (std::numeric_limits<uint64_t>::max() - kWireHeaderBytes) / kWireDeltaBytes)
        return false;
    out_size = kWireHeaderBytes + delta_count * kWireDeltaBytes;
    return true;
}

template<class T>
void append_little_endian(std::vector<uint8_t>& bytes, T value)
{
    using Unsigned = typename std::make_unsigned<T>::type;
    Unsigned encoded = static_cast<Unsigned>(value);
    for (size_t index = 0u; index < sizeof(T); ++index) {
        bytes.emplace_back(static_cast<uint8_t>(encoded & Unsigned{0xffu}));
        encoded >>= 8u;
    }
}

void append_key(std::vector<uint8_t>& bytes, const SurfacePaintCellKey& key)
{
    append_little_endian(bytes, key.facet_id);
    append_little_endian(bytes, key.level);
    append_little_endian<uint16_t>(bytes, 0u);
    append_little_endian(bytes, key.child_path);
}

void append_node_value(
    std::vector<uint8_t>& bytes,
    const SurfacePaintHierarchyJournalV2NodeValue& value)
{
    append_little_endian(bytes, static_cast<uint8_t>(value.kind));
    append_little_endian(bytes, static_cast<uint8_t>(value.state));
    append_little_endian(bytes, value.child_count);
    append_little_endian<uint8_t>(bytes, 0u);
    for (const SurfacePaintCellKey& child : value.children)
        append_key(bytes, child);
}

void hash_byte(uint64_t& hash, uint8_t value)
{
    hash ^= uint64_t(value);
    hash *= 1099511628211ull;
}

template<class T>
void hash_little_endian(uint64_t& hash, T value)
{
    using Unsigned = typename std::make_unsigned<T>::type;
    Unsigned encoded = static_cast<Unsigned>(value);
    for (size_t index = 0u; index < sizeof(T); ++index) {
        hash_byte(hash, static_cast<uint8_t>(encoded & Unsigned{0xffu}));
        encoded >>= 8u;
    }
}

void hash_key(uint64_t& hash, const SurfacePaintCellKey& key)
{
    hash_little_endian(hash, key.facet_id);
    hash_little_endian(hash, key.level);
    hash_little_endian<uint16_t>(hash, 0u);
    hash_little_endian(hash, key.child_path);
}

void hash_node_value(
    uint64_t& hash,
    const SurfacePaintHierarchyJournalV2NodeValue& value)
{
    hash_little_endian(hash, static_cast<uint8_t>(value.kind));
    hash_little_endian(hash, static_cast<uint8_t>(value.state));
    hash_little_endian(hash, value.child_count);
    hash_little_endian<uint8_t>(hash, 0u);
    for (const SurfacePaintCellKey& child : value.children)
        hash_key(hash, child);
}

class WireReader
{
public:
    explicit WireReader(const std::vector<uint8_t>& bytes) : m_bytes(bytes) {}

    template<class T>
    bool read(T& out)
    {
        if (m_offset > m_bytes.size() || sizeof(T) > m_bytes.size() - m_offset)
            return false;
        using Unsigned = typename std::make_unsigned<T>::type;
        Unsigned value = 0u;
        for (size_t index = 0u; index < sizeof(T); ++index)
            value |= Unsigned{m_bytes[m_offset + index]} << (8u * index);
        m_offset += sizeof(T);
        out = static_cast<T>(value);
        return true;
    }

    bool at_end() const { return m_offset == m_bytes.size(); }

private:
    const std::vector<uint8_t>& m_bytes;
    size_t                      m_offset = 0u;
};

bool read_key(WireReader& reader, SurfacePaintCellKey& out)
{
    SurfacePaintCellKey key;
    uint16_t reserved = 0u;
    if (!reader.read(key.facet_id) || !reader.read(key.level) ||
        !reader.read(reserved) || !reader.read(key.child_path) || reserved != 0u)
        return false;
    out = key;
    return true;
}

bool read_node_value(WireReader& reader, SurfacePaintHierarchyJournalV2NodeValue& out)
{
    uint8_t kind = 0u;
    uint8_t state = 0u;
    uint8_t child_count = 0u;
    uint8_t reserved = 0u;
    SurfacePaintHierarchyJournalV2NodeValue value;
    if (!reader.read(kind) || !reader.read(state) || !reader.read(child_count) ||
        !reader.read(reserved) || reserved != 0u)
        return false;
    value.kind = static_cast<SurfacePaintHierarchyNodeKind>(kind);
    value.state = static_cast<SurfacePaintState>(state);
    value.child_count = child_count;
    for (SurfacePaintCellKey& child : value.children) {
        if (!read_key(reader, child))
            return false;
    }
    out = value;
    return true;
}

bool same_physical_allocation(
    const SurfacePaintHierarchyJournalV2PhysicalProof& lhs,
    const SurfacePaintHierarchyJournalV2PhysicalProof& rhs)
{
    return lhs.slot == rhs.slot && lhs.generation == rhs.generation &&
           lhs.expected_generation == rhs.expected_generation;
}

} // namespace

bool SurfacePaintHierarchyJournalV2NodeValue::operator==(
    const SurfacePaintHierarchyJournalV2NodeValue& other) const
{
    return kind == other.kind && state == other.state &&
           child_count == other.child_count && children == other.children;
}

bool SurfacePaintHierarchyJournalV2PhysicalProof::operator==(
    const SurfacePaintHierarchyJournalV2PhysicalProof& other) const
{
    return slot == other.slot && generation == other.generation &&
           expected_generation == other.expected_generation && present == other.present;
}

bool SurfacePaintHierarchyJournalV2Delta::operator==(
    const SurfacePaintHierarchyJournalV2Delta& other) const
{
    return key == other.key && before == other.before && after == other.after;
}

bool SurfacePaintHierarchyJournalV2::operator==(
    const SurfacePaintHierarchyJournalV2& other) const
{
    return journal_version == other.journal_version && revision == other.revision &&
           facet_count == other.facet_count && deltas == other.deltas;
}

const char* surface_paint_hierarchy_journal_v2_result_name(
    SurfacePaintHierarchyJournalV2Result result)
{
    switch (result) {
    case SurfacePaintHierarchyJournalV2Result::Applied:                 return "applied";
    case SurfacePaintHierarchyJournalV2Result::NoChange:                return "no_change";
    case SurfacePaintHierarchyJournalV2Result::InvalidInput:            return "invalid_input";
    case SurfacePaintHierarchyJournalV2Result::RevisionMismatch:        return "revision_mismatch";
    case SurfacePaintHierarchyJournalV2Result::FacetCountMismatch:      return "facet_count_mismatch";
    case SurfacePaintHierarchyJournalV2Result::FacetOutOfRange:         return "facet_out_of_range";
    case SurfacePaintHierarchyJournalV2Result::DuplicateSequence:       return "duplicate_sequence";
    case SurfacePaintHierarchyJournalV2Result::BrokenChain:             return "broken_chain";
    case SurfacePaintHierarchyJournalV2Result::StalePhysicalGeneration: return "stale_physical_generation";
    case SurfacePaintHierarchyJournalV2Result::PhysicalProofMismatch:   return "physical_proof_mismatch";
    case SurfacePaintHierarchyJournalV2Result::BudgetExceeded:          return "budget_exceeded";
    case SurfacePaintHierarchyJournalV2Result::InvalidWire:             return "invalid_wire";
    case SurfacePaintHierarchyJournalV2Result::NonCanonical:            return "non_canonical";
    }
    return "unknown";
}

bool surface_paint_hierarchy_journal_v2_node_value_is_valid(
    const SurfacePaintCellKey& owner,
    const SurfacePaintHierarchyJournalV2NodeValue& value)
{
    if (!surface_paint_cell_key_is_valid(owner))
        return false;
    if (value.kind == SurfacePaintHierarchyNodeKind::Uniform) {
        if (!surface_paint_hierarchy_state_is_valid(value.state) || value.child_count != 0u)
            return false;
        return std::all_of(value.children.begin(), value.children.end(), zero_key);
    }
    if (value.kind != SurfacePaintHierarchyNodeKind::Mixed ||
        value.state != SurfacePaintState::Invalid ||
        value.child_count != kSurfacePaintChildCount ||
        owner.level >= kSurfacePaintMaxLevel)
        return false;
    for (uint8_t index = 0u; index < kSurfacePaintChildCount; ++index) {
        SurfacePaintCellKey expected;
        if (!surface_paint_child_cell_key(
                owner, static_cast<SurfacePaintChild>(index), expected) ||
            value.children[index] != expected)
            return false;
    }
    return true;
}

bool surface_paint_hierarchy_journal_v2_is_canonical(
    const SurfacePaintHierarchyJournalV2& journal)
{
    if (journal.journal_version != kSurfacePaintHierarchyJournalV2Version ||
        journal.facet_count == 0u)
        return false;
    const SurfacePaintCellKey* previous = nullptr;
    for (const SurfacePaintHierarchyJournalV2Delta& delta : journal.deltas) {
        if (!surface_paint_cell_key_is_valid(delta.key) ||
            delta.key.facet_id >= journal.facet_count ||
            !surface_paint_hierarchy_journal_v2_node_value_is_valid(delta.key, delta.before) ||
            !surface_paint_hierarchy_journal_v2_node_value_is_valid(delta.key, delta.after) ||
            delta.before == delta.after ||
            (previous != nullptr && !(*previous < delta.key)))
            return false;
        previous = &delta.key;
    }
    return true;
}

SurfacePaintHierarchyJournalV2Result surface_paint_canonicalize_hierarchy_journal_v2(
    const SurfacePaintRevision& frozen_revision,
    uint32_t facet_count,
    uint64_t raw_capacity,
    const SurfacePaintHostVector<SurfacePaintHierarchyJournalV2Mutation, SurfacePaintHostMemoryKind::Journal>& mutations,
    SurfacePaintHierarchyJournalV2& out_journal)
{
    if (facet_count == 0u)
        return SurfacePaintHierarchyJournalV2Result::InvalidInput;
    if (uint64_t(mutations.size()) > raw_capacity)
        return SurfacePaintHierarchyJournalV2Result::BudgetExceeded;

    SurfacePaintHostVector<const SurfacePaintHierarchyJournalV2Mutation*> ordered;
    ordered.reserve(mutations.size());
    for (const SurfacePaintHierarchyJournalV2Mutation& mutation : mutations) {
        if (mutation.mutation_version != kSurfacePaintHierarchyJournalV2Version ||
            mutation.sequence == 0u ||
            !surface_paint_cell_key_is_valid(mutation.key) ||
            !surface_paint_hierarchy_journal_v2_node_value_is_valid(mutation.key, mutation.before) ||
            !surface_paint_hierarchy_journal_v2_node_value_is_valid(mutation.key, mutation.after) ||
            !physical_proof_is_valid(mutation.physical))
            return SurfacePaintHierarchyJournalV2Result::InvalidInput;
        if (mutation.revision != frozen_revision)
            return SurfacePaintHierarchyJournalV2Result::RevisionMismatch;
        if (mutation.key.facet_id >= facet_count)
            return SurfacePaintHierarchyJournalV2Result::FacetOutOfRange;
        if (mutation.physical.present &&
            mutation.physical.generation != mutation.physical.expected_generation)
            return SurfacePaintHierarchyJournalV2Result::StalePhysicalGeneration;
        ordered.emplace_back(&mutation);
    }

    std::sort(ordered.begin(), ordered.end(),
              [](const auto* lhs, const auto* rhs) {
                  if (lhs->sequence != rhs->sequence)
                      return lhs->sequence < rhs->sequence;
                  return lhs->key < rhs->key;
              });
    for (size_t index = 1u; index < ordered.size(); ++index) {
        if (ordered[index - 1u]->sequence == ordered[index]->sequence)
            return SurfacePaintHierarchyJournalV2Result::DuplicateSequence;
    }

    // Fold mutations by key in one linear pass instead of one std::map insert
    // per record (the map's per-entry allocation dominates large journals).
    // Sorting by (key, sequence) keeps every key's mutations in append order,
    // exactly matching the previous map iteration order.
    std::sort(ordered.begin(), ordered.end(),
              [](const auto* lhs, const auto* rhs) {
                  if (lhs->key != rhs->key)
                      return lhs->key < rhs->key;
                  return lhs->sequence < rhs->sequence;
              });

    struct FoldedDelta
    {
        SurfacePaintHierarchyJournalV2Delta         delta;
        SurfacePaintHierarchyJournalV2PhysicalProof physical;
    };
    SurfacePaintHostVector<FoldedDelta> folded;
    folded.reserve(ordered.size());
    for (const SurfacePaintHierarchyJournalV2Mutation* mutation : ordered) {
        if (folded.empty() || folded.back().delta.key != mutation->key) {
            FoldedDelta first;
            first.delta.key = mutation->key;
            first.delta.before = mutation->before;
            first.delta.after = mutation->after;
            first.physical = mutation->physical;
            folded.emplace_back(std::move(first));
            continue;
        }
        FoldedDelta& current = folded.back();
        if (current.delta.after != mutation->before)
            return SurfacePaintHierarchyJournalV2Result::BrokenChain;
        if (current.physical.present && mutation->physical.present &&
            !same_physical_allocation(current.physical, mutation->physical))
            return SurfacePaintHierarchyJournalV2Result::PhysicalProofMismatch;
        if (!current.physical.present && mutation->physical.present)
            current.physical = mutation->physical;
        current.delta.after = mutation->after;
    }

    SurfacePaintHierarchyJournalV2 candidate;
    candidate.revision = frozen_revision;
    candidate.facet_count = facet_count;
    candidate.deltas.reserve(folded.size());
    for (const FoldedDelta& item : folded) {
        if (item.delta.before != item.delta.after)
            candidate.deltas.emplace_back(item.delta);
    }
    if (!surface_paint_hierarchy_journal_v2_is_canonical(candidate))
        return SurfacePaintHierarchyJournalV2Result::NonCanonical;
    const bool no_change = candidate.deltas.empty();
    out_journal = std::move(candidate);
    return no_change ? SurfacePaintHierarchyJournalV2Result::NoChange :
                       SurfacePaintHierarchyJournalV2Result::Applied;
}

SurfacePaintHierarchyJournalV2Result surface_paint_encode_hierarchy_journal_v2(
    const SurfacePaintHierarchyJournalV2& journal,
    uint64_t byte_capacity,
    std::vector<uint8_t>& out_bytes)
{
    if (!surface_paint_hierarchy_journal_v2_is_canonical(journal))
        return SurfacePaintHierarchyJournalV2Result::NonCanonical;
    if (journal.deltas.size() > std::numeric_limits<uint32_t>::max())
        return SurfacePaintHierarchyJournalV2Result::BudgetExceeded;
    uint64_t wire_size = 0u;
    if (!checked_wire_size(journal.deltas.size(), wire_size) ||
        wire_size > byte_capacity || wire_size > std::numeric_limits<size_t>::max())
        return SurfacePaintHierarchyJournalV2Result::BudgetExceeded;

    std::vector<uint8_t> candidate;
    candidate.reserve(static_cast<size_t>(wire_size));
    append_little_endian(candidate, kSurfacePaintHierarchyJournalV2WireMagic);
    append_little_endian(candidate, journal.journal_version);
    append_little_endian(candidate, journal.revision.mesh_revision);
    append_little_endian(candidate, journal.revision.domain_revision);
    append_little_endian(candidate, journal.revision.commit_revision);
    append_little_endian(candidate, journal.revision.stroke_id);
    append_little_endian(candidate, journal.facet_count);
    append_little_endian(candidate, static_cast<uint32_t>(journal.deltas.size()));
    for (const SurfacePaintHierarchyJournalV2Delta& delta : journal.deltas) {
        append_key(candidate, delta.key);
        append_node_value(candidate, delta.before);
        append_node_value(candidate, delta.after);
    }
    if (candidate.size() != wire_size)
        return SurfacePaintHierarchyJournalV2Result::InvalidWire;
    out_bytes = std::move(candidate);
    return SurfacePaintHierarchyJournalV2Result::Applied;
}

SurfacePaintHierarchyJournalV2Result surface_paint_decode_hierarchy_journal_v2(
    const std::vector<uint8_t>& bytes,
    const SurfacePaintRevision& expected_revision,
    uint32_t expected_facet_count,
    uint64_t delta_capacity,
    SurfacePaintHierarchyJournalV2& out_journal)
{
    if (expected_facet_count == 0u || bytes.size() < kWireHeaderBytes)
        return SurfacePaintHierarchyJournalV2Result::InvalidWire;
    WireReader reader(bytes);
    uint32_t magic = 0u;
    SurfacePaintHierarchyJournalV2 candidate;
    uint32_t delta_count = 0u;
    if (!reader.read(magic) || !reader.read(candidate.journal_version) ||
        !reader.read(candidate.revision.mesh_revision) ||
        !reader.read(candidate.revision.domain_revision) ||
        !reader.read(candidate.revision.commit_revision) ||
        !reader.read(candidate.revision.stroke_id) ||
        !reader.read(candidate.facet_count) || !reader.read(delta_count) ||
        magic != kSurfacePaintHierarchyJournalV2WireMagic ||
        candidate.journal_version != kSurfacePaintHierarchyJournalV2Version)
        return SurfacePaintHierarchyJournalV2Result::InvalidWire;
    if (candidate.revision != expected_revision)
        return SurfacePaintHierarchyJournalV2Result::RevisionMismatch;
    if (candidate.facet_count != expected_facet_count)
        return SurfacePaintHierarchyJournalV2Result::FacetCountMismatch;
    if (uint64_t(delta_count) > delta_capacity)
        return SurfacePaintHierarchyJournalV2Result::BudgetExceeded;
    uint64_t expected_size = 0u;
    if (!checked_wire_size(delta_count, expected_size) || expected_size != bytes.size())
        return SurfacePaintHierarchyJournalV2Result::InvalidWire;

    candidate.deltas.reserve(delta_count);
    for (uint32_t index = 0u; index < delta_count; ++index) {
        SurfacePaintHierarchyJournalV2Delta delta;
        if (!read_key(reader, delta.key) || !read_node_value(reader, delta.before) ||
            !read_node_value(reader, delta.after))
            return SurfacePaintHierarchyJournalV2Result::InvalidWire;
        candidate.deltas.emplace_back(std::move(delta));
    }
    if (!reader.at_end())
        return SurfacePaintHierarchyJournalV2Result::InvalidWire;
    if (!surface_paint_hierarchy_journal_v2_is_canonical(candidate))
        return SurfacePaintHierarchyJournalV2Result::NonCanonical;
    out_journal = std::move(candidate);
    return out_journal.deltas.empty() ? SurfacePaintHierarchyJournalV2Result::NoChange :
                                        SurfacePaintHierarchyJournalV2Result::Applied;
}

SurfacePaintHierarchyJournalV2Result surface_paint_hierarchy_journal_v2_identity_hash(
    const SurfacePaintHierarchyJournalV2& journal,
    uint64_t& out_hash)
{
    if (!surface_paint_hierarchy_journal_v2_is_canonical(journal))
        return SurfacePaintHierarchyJournalV2Result::NonCanonical;
    if (journal.deltas.size() > std::numeric_limits<uint32_t>::max())
        return SurfacePaintHierarchyJournalV2Result::BudgetExceeded;
    uint64_t wire_size = 0u;
    if (!checked_wire_size(journal.deltas.size(), wire_size))
        return SurfacePaintHierarchyJournalV2Result::BudgetExceeded;
    (void) wire_size;

    // Hash the exact wire fields directly. Large journals previously built a
    // second fixed-width byte vector (about 700 MiB for 4.7 M deltas) solely
    // to iterate it once here.
    uint64_t hash = 1469598103934665603ull;
    hash_little_endian(hash, kSurfacePaintHierarchyJournalV2WireMagic);
    hash_little_endian(hash, journal.journal_version);
    hash_little_endian(hash, journal.revision.mesh_revision);
    hash_little_endian(hash, journal.revision.domain_revision);
    hash_little_endian(hash, journal.revision.commit_revision);
    hash_little_endian(hash, journal.revision.stroke_id);
    hash_little_endian(hash, journal.facet_count);
    hash_little_endian(hash, static_cast<uint32_t>(journal.deltas.size()));
    for (const SurfacePaintHierarchyJournalV2Delta& delta : journal.deltas) {
        hash_key(hash, delta.key);
        hash_node_value(hash, delta.before);
        hash_node_value(hash, delta.after);
    }
    out_hash = hash;
    return SurfacePaintHierarchyJournalV2Result::Applied;
}

} // namespace Slic3r
