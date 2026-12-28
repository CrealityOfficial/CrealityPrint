#ifndef slic3r_SurfacePaintStore_hpp_
#define slic3r_SurfacePaintStore_hpp_

#include "SurfacePaintHierarchy.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <vector>

namespace Slic3r {

// This module owns a CPU-only, revisioned shadow of sparse surface-paint state.
// It accepts exact logical hierarchy data and produces immutable canonical
// snapshots for comparison with the current legacy selector/domain. It does
// not publish Model or FacetsAnnotation state, own undo history, adapt
// legacy mixed split trees, allocate GPU pages, or perform GL work. A mutable
// SurfacePaintStore requires caller-owned exclusive synchronization; immutable
// snapshots may be shared freely. The caller owns their publication.

using SurfacePaintVolumeId = uint64_t;

inline constexpr SurfacePaintVolumeId kSurfacePaintInvalidVolumeId        = std::numeric_limits<SurfacePaintVolumeId>::max();
inline constexpr uint32_t             kSurfacePaintStoreSnapshotVersion   = 2u;
inline constexpr uint32_t             kSurfacePaintStoreHashVersion       = 2u;
inline constexpr uint32_t             kSurfacePaintStoreAccountingVersion = 1u;

// Revisions identify the mesh topology, logical-domain contract, and current
// shadow commit respectively. They contain no stroke or GPU generation. A
// successful visible edit increments commit_revision exactly once; construction
// from an existing shadow seed preserves the caller-provided tuple.
struct SurfacePaintStoreRevision
{
    uint64_t mesh_revision   = 0u;
    uint64_t domain_revision = 0u;
    uint64_t commit_revision = 0u;

    bool operator==(const SurfacePaintStoreRevision& other) const;
    bool operator!=(const SurfacePaintStoreRevision& other) const { return !(*this == other); }
};

// P2A-W3 uses a deliberately small hard budget contract. max_explicit_nodes
// counts CPU hierarchy nodes, while max_accounted_bytes uses the versioned,
// deterministic accounting model reported below rather than allocator-specific
// heap introspection. P2A-W4 owns richer preflight and normalization budgets.
struct SurfacePaintStoreBudget
{
    uint64_t max_explicit_nodes  = std::numeric_limits<uint64_t>::max();
    uint64_t max_accounted_bytes = std::numeric_limits<uint64_t>::max();

    static SurfacePaintStoreBudget unlimited();
};

// Deterministic memory accounting for hard admission decisions. Registered
// facets are counted for diagnostics but do not allocate one root/page each;
// only volume records and explicit hierarchy nodes contribute variable bytes.
// Values are saturating uint64 byte/count totals under accounting_version.
struct SurfacePaintStoreMemoryUsage
{
    uint32_t accounting_version      = kSurfacePaintStoreAccountingVersion;
    uint64_t registered_volume_count = 0u;
    uint64_t registered_facet_count  = 0u;
    uint64_t explicit_node_count     = 0u;
    uint64_t store_metadata_bytes    = 0u;
    uint64_t volume_metadata_bytes   = 0u;
    uint64_t hierarchy_node_bytes    = 0u;
    uint64_t total_accounted_bytes   = 0u;
};

// Every mutating/build operation reports one explicit outcome. Failures never
// publish a partial candidate and preserve the caller-visible store byte-for-
// byte at the logical level. No result silently falls back to legacy behavior.
enum class SurfacePaintStoreResult : uint8_t {
    Applied = 0,
    NoChange,
    RevisionMismatch,
    InvalidInput,
    VolumeNotFound,
    FacetOutOfRange,
    HierarchyRejected,
    BudgetExceeded
};

const char* surface_paint_store_result_name(SurfacePaintStoreResult result);

// This compatibility Store exposes only visible state writes. A deep leaf
// write materializes the required mixed path atomically. Committed history
// belongs to the Page owner or the separate sparse structural Store.
enum class SurfacePaintStoreEditKind : uint8_t { WriteUniform = 0, WriteLeaf = 1, Invalid = 0xff };

struct SurfacePaintStoreEdit
{
    SurfacePaintStoreEditKind kind      = SurfacePaintStoreEditKind::Invalid;
    SurfacePaintVolumeId      volume_id = kSurfacePaintInvalidVolumeId;
    SurfacePaintCellKey       key;
    SurfacePaintState         state = SurfacePaintState::Invalid;
};

// One exact uniform source-facet value sampled from the current selector or
// domain. This is transient builder input, not a retained summary cache. Mixed
// legacy facets cannot be represented by this record and must be normalized or
// rejected by the P2A-W4 adapter before entering the store.
struct SurfacePaintUniformFacetSeed
{
    uint32_t          facet_id = 0u;
    SurfacePaintState state    = SurfacePaintState::Unpainted;
};

// Exact seed for one model volume. facet_count validates all logical keys;
// default_state creates implicit roots and therefore costs no per-facet node.
// uniform_facets may be in any order but must not contain duplicate facet ids.
struct SurfacePaintStoreVolumeSeed
{
    SurfacePaintVolumeId                      volume_id     = kSurfacePaintInvalidVolumeId;
    uint32_t                                  facet_count   = 0u;
    SurfacePaintState                         default_state = SurfacePaintState::Unpainted;
    std::vector<SurfacePaintUniformFacetSeed> uniform_facets;
};

// One exact visible leaf produced by a normalization adapter. The key uses the
// fixed SurfacePaint red-refinement hierarchy and state is categorical. Seeds
// for one volume must be pairwise non-overlapping: neither an equal key nor an
// ancestor/descendant pair is allowed. This transient value owns no selector,
// bitstream, physical page, GL resource, or committed Model state.
struct SurfacePaintNormalizedLeafSeed
{
    SurfacePaintCellKey key;
    SurfacePaintState   state = SurfacePaintState::Invalid;
};

// Exact normalized input for one shadow volume. Omitted cells inherit
// default_state, which lets adapters preserve an unpainted million-facet model
// without allocating one root per facet. normalized_leaves may arrive in any
// order; build_shadow_from_normalized validates the complete set before it
// publishes a candidate.
struct SurfacePaintStoreNormalizedVolumeSeed
{
    SurfacePaintVolumeId                        volume_id     = kSurfacePaintInvalidVolumeId;
    uint32_t                                    facet_count   = 0u;
    SurfacePaintState                           default_state = SurfacePaintState::Unpainted;
    std::vector<SurfacePaintNormalizedLeafSeed> normalized_leaves;
};

// Canonical per-volume value. hierarchy contains source-facet barycentric
// logical keys only; source summary caches and physical page identity are not
// part of this snapshot. Volumes are sorted by volume_id in their owner.
struct SurfacePaintStoreVolumeSnapshot
{
    SurfacePaintVolumeId          volume_id   = kSurfacePaintInvalidVolumeId;
    uint32_t                      facet_count = 0u;
    SurfacePaintHierarchySnapshot hierarchy;

    bool operator==(const SurfacePaintStoreVolumeSnapshot& other) const;
    bool operator!=(const SurfacePaintStoreVolumeSnapshot& other) const { return !(*this == other); }
};

// Immutable-by-convention canonical shadow snapshot. logical_hash excludes the
// revision tuple and budget so it identifies visible logical paint state; the
// snapshot equality still includes revision. No pending, undo, shadowed GPU
// subtree, selector cache, or physical allocation state is serialized here.
struct SurfacePaintStoreSnapshot
{
    uint32_t                                     snapshot_version = kSurfacePaintStoreSnapshotVersion;
    SurfacePaintStoreRevision                    revision;
    std::vector<SurfacePaintStoreVolumeSnapshot> volumes;
    uint64_t                                     logical_hash = 0u;

    bool operator==(const SurfacePaintStoreSnapshot& other) const;
    bool operator!=(const SurfacePaintStoreSnapshot& other) const { return !(*this == other); }
};

// Computes versioned FNV-1a over canonical logical fields with explicit
// little-endian encoding. Revisions, native padding, allocator order, and
// physical residency are excluded; this is not a cryptographic integrity hash.
uint64_t surface_paint_store_logical_hash(const SurfacePaintStoreSnapshot& snapshot);

// One read-only comparison sample captured from the current selector/domain.
// point uses exact source-facet barycentrics and expected_state is categorical;
// this value owns no selector pointer, world coordinate, or mutable cache.
struct SurfacePaintStoreQueryReference
{
    SurfacePaintVolumeId            volume_id = kSurfacePaintInvalidVolumeId;
    uint32_t                        facet_id  = 0u;
    SurfacePaintRationalBarycentric point;
    SurfacePaintState               expected_state = SurfacePaintState::Invalid;
};

// Deterministic mismatch summary for shadow diagnostics. first_mismatch_index
// is the input vector index or UINT64_MAX when all samples match. The report is
// written only after every reference has been validated and queried.
struct SurfacePaintStoreQueryComparison
{
    uint64_t query_count          = 0u;
    uint64_t mismatch_count       = 0u;
    uint64_t first_mismatch_index = std::numeric_limits<uint64_t>::max();
};

// Mutable correctness-first shadow store. It owns sparse hierarchy values for
// registered volumes but has no connection to the product's committed model
// state. All construction and edits use a temporary candidate and publish it
// to this object only after full validation and budget admission.
class SurfacePaintStore
{
public:
    SurfacePaintStore() = default;

    // Builds a complete shadow candidate from exact uniform selector/domain
    // observations. The output is unchanged on duplicate ids, invalid facets,
    // mixed/invalid states, or budget failure. No legacy source is modified.
    static SurfacePaintStoreResult build_shadow(const SurfacePaintStoreRevision&                revision,
                                                const SurfacePaintStoreBudget&                  budget,
                                                const std::vector<SurfacePaintStoreVolumeSeed>& seeds,
                                                SurfacePaintStore&                              out_store);

    // Builds a complete CPU shadow from exact fixed-hierarchy leaves. The
    // caller must have proved any legacy conversion exact before calling this
    // interface. Validation, hierarchy writes, and budget admission occur on a
    // private candidate; every failure leaves out_store unchanged. This method
    // performs no selector mutation, thread synchronization, or GL work.
    static SurfacePaintStoreResult build_shadow_from_snapshot(const SurfacePaintStoreRevision& revision,
                                                              const SurfacePaintStoreBudget& budget,
                                                              const SurfacePaintStoreVolumeSnapshot& volume,
                                                              SurfacePaintStore& out_store);

    static SurfacePaintStoreResult build_shadow_from_normalized(const SurfacePaintStoreRevision&                          revision,
                                                                const SurfacePaintStoreBudget&                            budget,
                                                                const std::vector<SurfacePaintStoreNormalizedVolumeSeed>& seeds,
                                                                SurfacePaintStore&                                        out_store);

    // Returns a deep independent CPU value. Subsequent edits to either copy do
    // not affect the other; neither copy is automatically published anywhere.
    SurfacePaintStore clone() const;

    const SurfacePaintStoreRevision& revision() const { return m_revision; }
    const SurfacePaintStoreBudget&   budget() const { return m_budget; }
    size_t                           volume_count() const { return m_volumes.size(); }

    // Applies one visible edit against an exact expected revision. A changed
    // candidate increments commit_revision, passes the hard budget, and then
    // replaces this shadow atomically from the caller's perspective. Failure
    // or a canonical no-op leaves the revision and all visible state unchanged.
    // The caller must serialize access; this method performs no thread locking.
    SurfacePaintStoreResult apply_edit(const SurfacePaintStoreRevision& expected_revision, const SurfacePaintStoreEdit& edit);

    // Queries source-facet barycentric state within one registered volume.
    // facet_id must be less than that volume's facet_count. Failure leaves both
    // outputs unchanged and performs no world-space approximation or fallback.
    bool query(SurfacePaintVolumeId                   volume_id,
               uint32_t                               facet_id,
               const SurfacePaintRationalBarycentric& point,
               SurfacePaintCellKey&                   out_key,
               SurfacePaintState&                     out_state) const;

    // Resolves a logical key only when its whole region is uniform. Exact mixed
    // nodes, unknown volumes, and out-of-range facets return false and preserve
    // out_state.
    bool resolve_visible_state(SurfacePaintVolumeId volume_id, const SurfacePaintCellKey& key, SurfacePaintState& out_state) const;

    // Compares exact point queries with categorical observations supplied by
    // the current selector/domain. The store remains read-only and retains no
    // source summary. Invalid references return an explicit result and leave
    // out_comparison unchanged; mismatches are valid diagnostic output.
    SurfacePaintStoreResult compare_shadow_queries(const std::vector<SurfacePaintStoreQueryReference>& references,
                                                   SurfacePaintStoreQueryComparison&                   out_comparison) const;

    // Returns the deterministic retained-state admission estimate without
    // modifying the store. It is not allocator heap introspection and does not
    // include the temporary clone peak used to make an edit failure-atomic.
    SurfacePaintStoreMemoryUsage memory_usage() const;

    // Returns a canonical deep value sorted by volume and logical key. The
    // source store is not mutated and the returned snapshot owns no GL state.
    SurfacePaintStoreSnapshot snapshot() const;

    // Returns the visible logical-state hash from snapshot(); revision and
    // budget are deliberately excluded from this comparison identity.
    uint64_t logical_hash() const;

private:
    struct VolumeRecord
    {
        uint32_t                    facet_count = 0u;
        SurfacePaintSparseHierarchy hierarchy;

        VolumeRecord() = default;
        VolumeRecord(uint32_t count, SurfacePaintState default_state) : facet_count(count), hierarchy(default_state) {}
    };

    using VolumeMap = std::map<SurfacePaintVolumeId, VolumeRecord>;

    bool within_budget(const SurfacePaintStoreMemoryUsage& usage) const;

    SurfacePaintStoreRevision m_revision;
    SurfacePaintStoreBudget   m_budget = SurfacePaintStoreBudget::unlimited();
    VolumeMap                 m_volumes;
};

} // namespace Slic3r

#endif // slic3r_SurfacePaintStore_hpp_
