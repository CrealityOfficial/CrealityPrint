#ifndef slic3r_SurfacePaint_SurfacePaintJournal_hpp_
#define slic3r_SurfacePaint_SurfacePaintJournal_hpp_

#include "SurfacePaintTypes.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <vector>

namespace Slic3r {

// Converts one legacy triangular micro-cell into the stable dyadic hierarchy
// key used by the journal. subdivision must be a power of two; local_u/local_v
// identify the lower-left grid vertex and flipped selects the upper triangle.
// The conversion uses the exact rational centroid, so it is independent of
// floating-point rounding and of any transient GPU page or buffer index.
bool surface_paint_journal_micro_cell_key(uint32_t             facet_id,
                                          uint32_t             subdivision,
                                          uint32_t             local_u,
                                          uint32_t             local_v,
                                          bool                 flipped,
                                          SurfacePaintCellKey& out_key);

// P4-W1 first-touch journal contract. The journal is a CPU-owned value object
// for one frozen stroke revision. It records logical keys, never physical page
// identity, as durable delta identity. A physical slot/generation may appear
// only as transient validation evidence for a GPU producer and is never used
// to order, hash, persist, or look up a paint cell. This module performs no GL
// work, Store publication, ModelVolume mutation, selector import, undo-stack
// mutation, or thread synchronization; its caller owns serialization.

inline constexpr uint32_t kSurfacePaintJournalVersion = 1u;
inline constexpr uint32_t kSurfacePaintJournalInvalidSlot = std::numeric_limits<uint32_t>::max();

// Delta kind describes which logical property changes. Header and child-version
// words are opaque, versioned values owned by the sparse hierarchy/page layer;
// preserving both old and final new values prevents an undo from losing a
// parent-uniform override's hidden subtree version.
enum class SurfacePaintJournalDeltaKind : uint8_t {
    Label = 0,
    UniformOverride,
    ChildLink,
    Invalid = 0xff
};

// A transient GPU producer can prove that its physical page did not get reused
// during a stroke by carrying this pair. present=false means no physical proof
// was supplied. The logical key is still the only journal identity.
struct SurfacePaintJournalPhysicalRef
{
    uint32_t slot       = kSurfacePaintJournalInvalidSlot;
    uint32_t generation = 0u;
    bool     present    = false;

    bool operator==(const SurfacePaintJournalPhysicalRef& other) const;
    bool operator!=(const SurfacePaintJournalPhysicalRef& other) const { return !(*this == other); }
};

// One requested change supplied by a CPU reference or a future GPU readback.
// old_* must exactly describe the state currently visible to this stroke's
// working set; new_* is the desired final value. The journal never applies the
// mutation itself, which keeps P4-W1 independent from P4-W2 Store publishing.
struct SurfacePaintJournalMutation
{
    SurfacePaintCellKey         key;
    SurfacePaintJournalDeltaKind kind = SurfacePaintJournalDeltaKind::Invalid;
    uint32_t                    old_header = 0u;
    uint32_t                    new_header = 0u;
    SurfacePaintState           old_state = SurfacePaintState::Invalid;
    SurfacePaintState           new_state = SurfacePaintState::Invalid;
    uint32_t                    old_child_version = 0u;
    uint32_t                    new_child_version = 0u;
    SurfacePaintJournalPhysicalRef physical;
};

// Canonical first-touch entry. old_* are immutable after the first accepted
// touch; later writes to the same key update only new_*. stroke_seq and
// domain_revision are copied from the frozen revision so a journal cannot be
// replayed into another stroke/domain by accident.
struct SurfacePaintJournalDelta
{
    SurfacePaintCellKey          key;
    SurfacePaintJournalDeltaKind kind = SurfacePaintJournalDeltaKind::Invalid;
    uint32_t                     old_header = 0u;
    uint32_t                     new_header = 0u;
    SurfacePaintState            old_state = SurfacePaintState::Invalid;
    SurfacePaintState            new_state = SurfacePaintState::Invalid;
    uint32_t                     old_child_version = 0u;
    uint32_t                     new_child_version = 0u;
    uint64_t                     stroke_seq = 0u;
    uint64_t                     domain_revision = 0u;
    SurfacePaintJournalPhysicalRef physical;
};

enum class SurfacePaintJournalResult : uint8_t {
    Applied = 0,
    Updated,
    NoChange,
    RevisionMismatch,
    OldValueMismatch,
    GenerationMismatch,
    InvalidInput,
    Overflow,
    Failed
};

const char* surface_paint_journal_result_name(SurfacePaintJournalResult result);

// One stroke-local first-touch log. begin() resets all retained entries and
// freezes the supplied revision. capacity is a hard entry count: overflow
// marks the entire journal failed, adds no truncated entry, and requires the
// caller to cancel/recover the whole stroke. rollback_deltas() is value-only
// reverse data; applying it to a working state is deliberately left to a later
// transactional owner.
class SurfacePaintJournal
{
public:
    SurfacePaintJournal() = default;

    SurfacePaintJournalResult begin(const SurfacePaintRevision& revision, uint64_t capacity);
    SurfacePaintJournalResult record(const SurfacePaintJournalMutation& mutation);
    SurfacePaintJournalResult record(const SurfacePaintRevision& revision, const SurfacePaintJournalMutation& mutation);

    bool active() const { return m_active; }
    bool failed() const { return m_failed; }
    const SurfacePaintRevision& revision() const { return m_revision; }
    uint64_t capacity() const { return m_capacity; }
    size_t delta_count() const { return m_deltas.size(); }
    const std::vector<SurfacePaintJournalDelta>& deltas() const { return m_deltas; }

    // Produces reverse-order mutations where each original final value becomes
    // the rollback old value and each first-touch old value becomes the rollback
    // final value. The journal itself remains unchanged and can be inspected for
    // diagnostics after the caller has cancelled the working GPU/CPU state.
    std::vector<SurfacePaintJournalDelta> rollback_deltas() const;

    void reset();

private:
    using DeltaIndexMap = std::map<SurfacePaintCellKey, size_t>;

    static bool mutation_is_valid(const SurfacePaintJournalMutation& mutation);
    static bool values_match_current(const SurfacePaintJournalDelta& delta,
                                     const SurfacePaintJournalMutation& mutation);

    SurfacePaintRevision             m_revision;
    uint64_t                         m_capacity = 0u;
    bool                             m_active = false;
    bool                             m_failed = false;
    std::vector<SurfacePaintJournalDelta> m_deltas;
    DeltaIndexMap                    m_indices;
};

} // namespace Slic3r

#endif // slic3r_SurfacePaint_SurfacePaintJournal_hpp_
