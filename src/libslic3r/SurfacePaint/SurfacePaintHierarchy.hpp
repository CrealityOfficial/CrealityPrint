#ifndef slic3r_SurfacePaintHierarchy_hpp_
#define slic3r_SurfacePaintHierarchy_hpp_

#include "SurfacePaintTypes.hpp"
#include "SurfacePaintSubdivision.hpp"
#include "SurfacePaintNodeBlocks.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace Slic3r {

// This module is the CPU reference contract for sparse triangular addressing
// and visible categorical state. SurfacePaintSparseHierarchy owns a mutable
// logical reference tree, but it is not the product's committed authority and
// has no revision, transaction, undo, persistence, physical-page, or GL state.
// Concurrent const access is allowed only while no caller mutates the same
// instance; writers require caller-owned exclusive synchronization. Future CPU
// stores and GPU shaders must preserve these key bits, child geometry, visible
// inheritance, and boundary decisions bit-exactly without copying the map used
// by this correctness-first implementation as a physical GPU layout.

// Stable child labels for one full red refinement. The numeric values are part
// of the logical-key contract: a value occupies exactly two child_path bits and
// must not be reordered without a domain-format version change.
//
// Parent vertices are (v0, v1, v2), and edge midpoints are m01, m12, m20:
//
//                         v2
//                         /\
//                        /  \
//                     m20----m12
//                      / \  / \
//                     /   \/   \
//                    v0---m01---v1
//
//   Corner0 = (v0, m01, m20)     Corner1 = (m01, v1, m12)
//   Corner2 = (m12, v2, m20)     Center  = (m01, m12, m20)
//
// Vertex order is counter-clockwise when the parent is counter-clockwise. It
// deliberately matches TriangleSelector's split_sides=3 child geometry.
enum class SurfacePaintChild : uint8_t { Corner0 = 0, Corner1 = 1, Corner2 = 2, Center = 3, Invalid = 0xff };

inline constexpr uint8_t  kSurfacePaintChildCount                         = 4u;
inline constexpr uint32_t kSurfacePaintTriangleSelectorPermutationVersion = 1u;
inline constexpr uint8_t  kSurfacePaintInvalidChildIndex                  = 0xffu;
inline constexpr uint32_t kSurfacePaintHierarchySnapshotVersion           = 2u;
inline constexpr uint32_t kSurfacePaintHierarchyHashVersion               = 2u;

// Exact source-facet barycentric coordinates at a dyadic hierarchy level. The
// three numerators sum to 2^level; the denominator is intentionally derived
// from the containing SurfacePaintDyadicTriangle so vertices stay compact.
struct SurfacePaintDyadicBarycentric
{
    std::array<uint64_t, 3> numerator{{0u, 0u, 0u}};

    bool operator==(const SurfacePaintDyadicBarycentric& other) const { return numerator == other.numerator; }
    bool operator!=(const SurfacePaintDyadicBarycentric& other) const { return !(*this == other); }
};

// Exact source-facet geometry for a logical cell. This CPU value owns no mesh,
// page, GPU buffer, or GL context. Callers may freely copy it across CPU worker
// threads; synchronization is required only for storage owned by the caller.
struct SurfacePaintDyadicTriangle
{
    uint16_t                                     level = 0;
    std::array<SurfacePaintDyadicBarycentric, 3> vertices;
};

// Exact rational source-facet barycentric point accepted by hierarchy lookup.
// numerator[0..2] must sum to denominator, and denominator must be nonzero.
// A general rational representation is used so tests, importers, and future
// adapters do not need floating point or a particular fixed-point precision.
struct SurfacePaintRationalBarycentric
{
    std::array<uint64_t, 3> numerator{{0u, 0u, 0u}};
    uint64_t                denominator = 0;
};

// Refine one valid dyadic triangle, or remap an exact point to the lowest
// containing child. Both accept aliased input/output and preserve outputs on failure.
bool surface_paint_subdivision_child_triangle(const SurfacePaintDyadicTriangle& parent, SurfacePaintSubdivision subdivision,
                                            SurfacePaintChild child, SurfacePaintDyadicTriangle& out_triangle);
bool surface_paint_subdivision_select_child(SurfacePaintSubdivision subdivision, const SurfacePaintRationalBarycentric& point,
                                          SurfacePaintChild& out_child, SurfacePaintRationalBarycentric& out_local);

bool surface_paint_child_is_valid(SurfacePaintChild child);
bool surface_paint_rational_barycentric_is_valid(const SurfacePaintRationalBarycentric& point);

// Creates the L0 identity for a source facet. Logical identity contains no
// physical page slot or generation, so allocation, compaction, and reload do
// not affect the returned key.
SurfacePaintCellKey surface_paint_root_cell_key(uint32_t facet_id);

// Appends one child to parent. The root child is stored in bits [1:0], the next
// child in [3:2], and so on. Failure (invalid input or level overflow) leaves
// out_child unchanged. This is a pure CPU operation and performs no allocation.
bool surface_paint_child_cell_key(const SurfacePaintCellKey& parent, SurfacePaintChild child, SurfacePaintCellKey& out_child);

// Removes the deepest child. Root has no parent. Failure leaves out_parent
// unchanged, including when input and output refer to the same object.
bool surface_paint_parent_cell_key(const SurfacePaintCellKey& child, SurfacePaintCellKey& out_parent);

// Decodes a one-based depth: depth 1 is the root's child, and depth key.level
// is the deepest child. Failure leaves out_child unchanged.
bool surface_paint_cell_child_at_depth(const SurfacePaintCellKey& key, uint16_t depth, SurfacePaintChild& out_child);

// Returns true for reflexive ancestry. Both keys must be valid and belong to
// the same source facet. Physical residency never participates in the result.
bool surface_paint_cell_is_ancestor(const SurfacePaintCellKey& ancestor, const SurfacePaintCellKey& descendant);

// Red-only convenience: reconstructs the exact dyadic source-facet triangle addressed by key. All
// calculations are integer-only. Failure leaves out_triangle unchanged.
bool surface_paint_cell_dyadic_triangle(const SurfacePaintCellKey& key, SurfacePaintDyadicTriangle& out_triangle);

// Red-only convenience: finds the unique logical cell containing point at target_level. Boundary
// ownership is deterministic: Corner0, Corner1, then Corner2 win equality with
// their opposite half-plane; Center receives points strictly below all three
// half-planes. The algorithm transforms exact local barycentrics at each level,
// uses no world coordinates, and leaves out_key unchanged on failure.
bool surface_paint_lookup_cell_key(uint32_t                               facet_id,
                                   uint16_t                               target_level,
                                   const SurfacePaintRationalBarycentric& point,
                                   SurfacePaintCellKey&                   out_key);

// Maps the stable SurfacePaint child label to TriangleSelector's canonical
// split_sides=3 child index. The versioned mapping is explicit even though v1
// is identity; persistence adapters must not infer it from enum ordinals.
uint8_t surface_paint_triangle_selector_child_index(SurfacePaintChild child);

// A sparse node is either a uniform categorical region or a mixed parent with
// its descriptor's active children. Mixed nodes carry Invalid state and must
// never be reported as though the entire region had one material.
enum class SurfacePaintHierarchyNodeKind : uint8_t { Uniform = 0, Mixed = 1 };

// Canonical logical-node value used by snapshots and future adapters. It owns
// no parent pointer or physical allocation handle. The key is in source-facet
// barycentric hierarchy coordinates and remains stable across CPU containers.
struct SurfacePaintHierarchyNodeSnapshot
{
    SurfacePaintCellKey           key;
    SurfacePaintHierarchyNodeKind kind  = SurfacePaintHierarchyNodeKind::Uniform;
    SurfacePaintState             state = SurfacePaintState::Unpainted;
    SurfacePaintSubdivision       subdivision = SurfacePaintSubdivision::Red;

    bool operator==(const SurfacePaintHierarchyNodeSnapshot& other) const;
    bool operator!=(const SurfacePaintHierarchyNodeSnapshot& other) const { return !(*this == other); }
};

using SurfacePaintHierarchyNodes = SurfacePaintNodeBlocks<SurfacePaintHierarchyNodeSnapshot>;

class SurfacePaintSparseHierarchy;

// Immutable-by-convention, canonical CPU snapshot. nodes are sorted by the
// stable SurfacePaintCellKey ordering after recursively collapsing redundant
// uniform subtrees and omitting roots equal to default_state. snapshot_version
// changes if this logical serialization contract becomes incompatible.
struct SurfacePaintHierarchySnapshot
{
    uint32_t                                       snapshot_version = kSurfacePaintHierarchySnapshotVersion;
    SurfacePaintState                              default_state    = SurfacePaintState::Unpainted;
    SurfacePaintHierarchyNodes nodes;

    bool operator==(const SurfacePaintHierarchySnapshot& other) const;
    bool operator!=(const SurfacePaintHierarchySnapshot& other) const { return !(*this == other); }
};

// Validates the complete canonical logical-tree grammar used at publication
// boundaries. Besides field/range checks this requires strict key ordering,
// complete mixed nodes, no descendants below uniform nodes, and no
// immediately collapsible equal-child subtree. facet_id range remains a
// mesh-owner responsibility because a standalone snapshot contains no mesh.
bool surface_paint_hierarchy_snapshot_is_valid(
    const SurfacePaintHierarchySnapshot& snapshot);

// Validates the parent/child grammar of one sorted facet range. Callers check
// individual node fields and ordering before using this bounded cursor walk.
bool surface_paint_hierarchy_facet_grammar_is_valid(SurfacePaintHierarchyNodes::const_iterator first,
                                                 SurfacePaintHierarchyNodes::const_iterator last);

// Reconstructs a hierarchy from a canonical snapshot using only logical keys.
// The candidate is validated and round-tripped before it replaces out_hierarchy;
// failure therefore leaves the output unchanged. No physical page identity,
// hidden subtree, revision, allocator order, or GL state is restored here.
bool surface_paint_hierarchy_from_snapshot(
    const SurfacePaintHierarchySnapshot& snapshot,
    SurfacePaintSparseHierarchy& out_hierarchy);

// Hot-path variant for callers that already validated the canonical snapshot.
// Adopts its immutable node blocks without a map rebuild or payload copy. The
// canonical logical format/hash and the caller's validation duty are unchanged.
bool surface_paint_hierarchy_from_canonical_snapshot(
    const SurfacePaintHierarchySnapshot& snapshot,
    SurfacePaintSparseHierarchy& out_hierarchy);

// Computes the versioned logical hash directly from an already canonical
// snapshot. The function does not reconstruct a mutable hierarchy and is used
// by transaction builders that already validated the snapshot grammar. This
// keeps hash identity identical to SurfacePaintSparseHierarchy::logical_hash()
// while avoiding an O(N log N) deserialize/serialize round trip.
uint64_t surface_paint_hierarchy_snapshot_logical_hash(
    const SurfacePaintHierarchySnapshot& snapshot);

// Correctness-first sparse logical tree used as the CPU reference for later
// SurfacePaintStore and GPU implementations. An absent facet root is an
// implicit uniform node with default_state. Refinement materializes only the
// requested path and active children per split; it never allocates a dense LOD.
// Uniform writes replace visible descendants. This class intentionally does
// not retain shadow history: undo/version ownership belongs to later store and
// transaction owners, while this class models only the current visible state. It
// also owns no mesh revision or facet count: callers must validate facet_id
// against the source mesh before constructing or querying logical keys.
class SurfacePaintSparseHierarchy
{
public:
    // Throws std::invalid_argument when default_state is neither a business
    // state nor the structural-only Inherited bootstrap sentinel. Construction
    // allocates no facet roots or high-LOD nodes.
    explicit SurfacePaintSparseHierarchy(SurfacePaintState default_state = SurfacePaintState::Unpainted);

    SurfacePaintState default_state() const { return m_default_state; }
    size_t            explicit_node_count() const { return m_compact ? m_compact->nodes.size() : m_nodes.size(); }

    // Resolves one source-facet rational point to the shallowest uniform node
    // that determines its visible state. Coordinates follow the exact P2A-W1
    // barycentric contract. Failure leaves both outputs unchanged; no fallback
    // to world-space or approximate leaf lookup is performed.
    bool query(uint32_t                               facet_id,
               const SurfacePaintRationalBarycentric& point,
               SurfacePaintCellKey&                   out_key,
               SurfacePaintState&                     out_state) const;

    // Splits key into the descriptor's uniform children inheriting its current visible
    // state. Missing ancestors are materialized lazily. Refining an existing
    // mixed node is idempotent. Invalid keys and level overflow return false
    // without changing the hierarchy.
    bool refine(const SurfacePaintCellKey& key, SurfacePaintSubdivision subdivision = SurfacePaintSubdivision::Red);

    // Resolve an existing logical address against this hierarchy. Implicit roots
    // have root geometry. A uniform leaf has no addressable children.
    bool cell_dyadic_triangle(const SurfacePaintCellKey& key, SurfacePaintDyadicTriangle& out_triangle) const;

    // Replaces key and every visible descendant with one uniform state. This
    // is the CPU semantic reference for a fully-covered brush cell. Missing
    // ancestors are materialized lazily; invalid input returns false without
    // changing the hierarchy.
    bool write_uniform(const SurfacePaintCellKey& key, SurfacePaintState state);

    // Writes an unsplit logical leaf without overriding a mixed subtree.
    // Missing ancestors/key are materialized by inheritance. If key is already
    // mixed, or either argument is invalid, the call returns false and leaves
    // current visible state unchanged.
    bool write_leaf(const SurfacePaintCellKey& key, SurfacePaintState state);

    // Returns the uniform state visible over all of key. Descendants below a
    // uniform ancestor inherit lazily. Exact mixed nodes return false rather
    // than pretending to be source-facet uniform. Failure leaves out_state
    // unchanged.
    bool resolve_visible_state(const SurfacePaintCellKey& key, SurfacePaintState& out_state) const;

    // Recursively collapses equal uniform children under key. A default-valued
    // facet root becomes implicit and is removed. The return value reports
    // whether stored topology changed; invalid or already canonical input is a
    // no-op returning false.
    bool collapse_uniform_subtree(const SurfacePaintCellKey& key);

    // Replaces the whole value by sharing an already-canonical block snapshot
    // (no per-node construction or payload copy). The caller
    // must guarantee the snapshot is valid; default_state must match. Returns
    // false without changing the value when the default states disagree.
    bool replace_from_canonical_snapshot(
        const SurfacePaintHierarchySnapshot& snapshot);

    // Returns a canonical, allocation-order-independent logical snapshot. The
    // source object is not mutated. No physical page or hidden history enters
    // the snapshot.
    SurfacePaintHierarchySnapshot snapshot() const;

    // O(1) shared export for compact canonical authorities; O(N) export for a
    // mutable CPU-reference tree. Unlike snapshot(), this does not canonicalize
    // a mutable reference tree. The caller owns that precondition.
    SurfacePaintHierarchySnapshot snapshot_assuming_canonical() const;

    // Exact retained-storage proof, without exporting a mutable reference tree
    // or hashing nodes. False is only a cache miss; the caller must then run
    // its normal validation. Metadata and every immutable block range match.
    bool shares_canonical_snapshot(const SurfacePaintHierarchySnapshot& snapshot) const;

    // FNV-1a over the canonical snapshot using explicit little-endian field
    // encoding. The result is reproducible across map insertion order and must
    // not be used as a cryptographic integrity check.
    uint64_t logical_hash() const;

private:
    struct Node
    {
        SurfacePaintHierarchyNodeKind kind  = SurfacePaintHierarchyNodeKind::Uniform;
        SurfacePaintState             state = SurfacePaintState::Unpainted;
        SurfacePaintSubdivision       subdivision = SurfacePaintSubdivision::Red;
    };

    using NodeMap = std::map<SurfacePaintCellKey, Node, std::less<SurfacePaintCellKey>,
        SurfacePaintHostAllocator<std::pair<const SurfacePaintCellKey, Node>, SurfacePaintHostMemoryKind::ReferenceTree>>;
    // Product authority keeps canonical blocks. Only the mutable CPU reference
    // writer materializes a map; all product queries/exports/history stay shared.
    void materialize_reference_nodes();
    bool find_node(const SurfacePaintCellKey& key, Node& out) const;
    std::shared_ptr<const SurfacePaintHierarchySnapshot> m_compact;

    // Invalid here means materialize the leaf without splitting it.
    NodeMap::iterator materialize(const SurfacePaintCellKey& key, SurfacePaintSubdivision leaf_split = SurfacePaintSubdivision::Invalid);
    void              split_uniform(NodeMap::iterator node, SurfacePaintSubdivision subdivision);
    void              erase_descendants(const SurfacePaintCellKey& key);
    bool              collapse_recursive(const SurfacePaintCellKey& key);
    void              canonicalize();

    SurfacePaintState m_default_state = SurfacePaintState::Unpainted;
    NodeMap           m_nodes;
};

} // namespace Slic3r

#endif // slic3r_SurfacePaintHierarchy_hpp_
