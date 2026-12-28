#ifndef slic3r_SurfacePaint_SurfacePaintHierarchyJournalV2_hpp_
#define slic3r_SurfacePaint_SurfacePaintHierarchyJournalV2_hpp_

#include "SurfacePaintHierarchy.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace Slic3r {

// Journal v2 is the CPU reference contract for compact structural readback.
// A producer may append mutations in any order, but every mutation carries a
// stroke-local sequence. Canonicalization orders those sequences, freezes the
// first before value for each logical key, verifies every subsequent before
// value against the previous after value, and retains only the final after
// value. Physical page identity is accepted solely as transient validation
// evidence and is deliberately absent from the canonical journal and wire
// codec. This module owns no GL object, hierarchy, Store, history, or lock;
// callers must serialize access and publish the resulting transaction.

inline constexpr uint32_t kSurfacePaintHierarchyJournalV2Version = 2u;
inline constexpr uint32_t kSurfacePaintHierarchyJournalV2WireMagic = 0x324a4853u; // "SHJ2" in little endian.
inline constexpr uint32_t kSurfacePaintHierarchyJournalV2InvalidSlot =
    std::numeric_limits<uint32_t>::max();

// A complete logical value for one hierarchy node. Uniform nodes have a valid
// categorical state and no children. Mixed nodes have Invalid state and the
// four exact logical child identities in SurfacePaintChild order. Requiring
// the complete child identities makes link changes reversible without ever
// persisting a page slot, generation, pointer, or allocator epoch.
struct SurfacePaintHierarchyJournalV2NodeValue
{
    SurfacePaintHierarchyNodeKind       kind = SurfacePaintHierarchyNodeKind::Uniform;
    SurfacePaintState                   state = SurfacePaintState::Unpainted;
    uint8_t                             child_count = 0u;
    std::array<SurfacePaintCellKey, 4u> children{};

    bool operator==(const SurfacePaintHierarchyJournalV2NodeValue& other) const;
    bool operator!=(const SurfacePaintHierarchyJournalV2NodeValue& other) const
    {
        return !(*this == other);
    }
};

// Optional proof copied from a frozen GPU allocator tuple. expected_generation
// is the generation captured before readback; generation is the value carried
// by the record. A mismatch is rejected as stale input. The proof is never
// copied into a canonical delta, encoded bytes, equality, or identity hash.
struct SurfacePaintHierarchyJournalV2PhysicalProof
{
    uint32_t slot = kSurfacePaintHierarchyJournalV2InvalidSlot;
    uint32_t generation = 0u;
    uint32_t expected_generation = 0u;
    bool     present = false;

    bool operator==(const SurfacePaintHierarchyJournalV2PhysicalProof& other) const;
    bool operator!=(const SurfacePaintHierarchyJournalV2PhysicalProof& other) const
    {
        return !(*this == other);
    }
};

// One producer record. revision must equal the frozen batch revision exactly,
// including stroke_id. sequence is nonzero and unique within the batch; it is
// the sole ordering authority for repeated writes to the same logical key.
struct SurfacePaintHierarchyJournalV2Mutation
{
    uint32_t                                      mutation_version = kSurfacePaintHierarchyJournalV2Version;
    SurfacePaintRevision                          revision;
    uint64_t                                      sequence = 0u;
    SurfacePaintCellKey                           key;
    SurfacePaintHierarchyJournalV2NodeValue       before;
    SurfacePaintHierarchyJournalV2NodeValue       after;
    SurfacePaintHierarchyJournalV2PhysicalProof   physical;
};

// Canonical first-before/final-after delta. Mutations that return a key to its
// original value are omitted. Deltas are strictly sorted by logical key, so
// unrelated producer scheduling cannot change equality, bytes, or hash.
struct SurfacePaintHierarchyJournalV2Delta
{
    SurfacePaintCellKey                     key;
    SurfacePaintHierarchyJournalV2NodeValue before;
    SurfacePaintHierarchyJournalV2NodeValue after;

    bool operator==(const SurfacePaintHierarchyJournalV2Delta& other) const;
    bool operator!=(const SurfacePaintHierarchyJournalV2Delta& other) const
    {
        return !(*this == other);
    }
};

struct SurfacePaintHierarchyJournalV2
{
    uint32_t                                         journal_version = kSurfacePaintHierarchyJournalV2Version;
    SurfacePaintRevision                             revision;
    uint32_t                                         facet_count = 0u;
    SurfacePaintHostVector<SurfacePaintHierarchyJournalV2Delta, SurfacePaintHostMemoryKind::Journal> deltas;

    bool operator==(const SurfacePaintHierarchyJournalV2& other) const;
    bool operator!=(const SurfacePaintHierarchyJournalV2& other) const
    {
        return !(*this == other);
    }
};

enum class SurfacePaintHierarchyJournalV2Result : uint8_t {
    Applied = 0,
    NoChange,
    InvalidInput,
    RevisionMismatch,
    FacetCountMismatch,
    FacetOutOfRange,
    DuplicateSequence,
    BrokenChain,
    StalePhysicalGeneration,
    PhysicalProofMismatch,
    BudgetExceeded,
    InvalidWire,
    NonCanonical
};

const char* surface_paint_hierarchy_journal_v2_result_name(
    SurfacePaintHierarchyJournalV2Result result);

// Validates the complete logical value against its owning key. This verifies
// the exact four immediate children for Mixed and the canonical zeroed unused
// child fields for Uniform; ignored payload cannot therefore alter a producer
// record without being diagnosed.
bool surface_paint_hierarchy_journal_v2_node_value_is_valid(
    const SurfacePaintCellKey& owner,
    const SurfacePaintHierarchyJournalV2NodeValue& value);

// Validates an already canonical journal: version, facet range, strict key
// sorting, complete node values, and no retained no-op. It intentionally has
// no capacity parameter because capacity is an admission policy, not identity.
bool surface_paint_hierarchy_journal_v2_is_canonical(
    const SurfacePaintHierarchyJournalV2& journal);

// Atomically canonicalizes one compact readback. raw_capacity bounds producer
// records before allocation/folding, rather than merely bounding the smaller
// canonical result. On every non-Applied/NoChange result out_journal is left
// unchanged. NoChange still returns a valid empty canonical journal.
SurfacePaintHierarchyJournalV2Result surface_paint_canonicalize_hierarchy_journal_v2(
    const SurfacePaintRevision& frozen_revision,
    uint32_t facet_count,
    uint64_t raw_capacity,
    const SurfacePaintHostVector<SurfacePaintHierarchyJournalV2Mutation, SurfacePaintHostMemoryKind::Journal>& mutations,
    SurfacePaintHierarchyJournalV2& out_journal);

// Encodes the canonical, physical-free representation in explicit little
// endian fields. byte_capacity is checked before out_bytes is modified. The
// wire format is deliberately fixed-width to keep GPU/CPU readback audits
// simple; decoder rejection is atomic and requires an exact expected tuple.
SurfacePaintHierarchyJournalV2Result surface_paint_encode_hierarchy_journal_v2(
    const SurfacePaintHierarchyJournalV2& journal,
    uint64_t byte_capacity,
    std::vector<uint8_t>& out_bytes);

SurfacePaintHierarchyJournalV2Result surface_paint_decode_hierarchy_journal_v2(
    const std::vector<uint8_t>& bytes,
    const SurfacePaintRevision& expected_revision,
    uint32_t expected_facet_count,
    uint64_t delta_capacity,
    SurfacePaintHierarchyJournalV2& out_journal);

// FNV-1a v1 over the exact canonical wire bytes. Because the wire contains no
// transient proof, compaction/reallocation cannot change this identity.
SurfacePaintHierarchyJournalV2Result surface_paint_hierarchy_journal_v2_identity_hash(
    const SurfacePaintHierarchyJournalV2& journal,
    uint64_t& out_hash);

} // namespace Slic3r

#endif // slic3r_SurfacePaint_SurfacePaintHierarchyJournalV2_hpp_
