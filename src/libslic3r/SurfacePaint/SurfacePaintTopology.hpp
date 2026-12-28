#ifndef slic3r_SurfacePaint_SurfacePaintTopology_hpp_
#define slic3r_SurfacePaint_SurfacePaintTopology_hpp_

// CPU-owned source-facet topology contract for surface painting. This module
// converts indexed triangle connectivity into exactly three half-edge records
// per source facet and provides exact dyadic edge-interval mapping for future
// traversal consumers. Adjacency is defined by vertex identity, never by a
// world/mesh-space tolerance. The module owns no committed paint state, GPU
// object, physical page, brush coverage, or traversal frontier; constructed
// values are immutable-by-convention and safe to read concurrently.

#include "SurfacePaintTypes.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

struct indexed_triangle_set;

namespace Slic3r {

inline constexpr uint8_t  kSurfacePaintFacetEdgeCount = 3u;
inline constexpr uint32_t kSurfacePaintInvalidFacet = std::numeric_limits<uint32_t>::max();
inline constexpr uint8_t  kSurfacePaintInvalidEdge = std::numeric_limits<uint8_t>::max();

// Classification flags for one directed source-facet edge. Manifold means the
// undirected edge has exactly two distinct, non-duplicate incident facets.
// Boundary, NonManifold, DuplicateFace, OppositeFace, and Degenerate all block
// traversal. InconsistentWinding remains traversable because its exact t mapping
// is known; a later normal/angle gate decides whether paint may cross it.
enum class PaintFacetEdgeFlag : uint16_t {
    None                = 0u,
    Boundary            = 1u << 0u,
    Manifold            = 1u << 1u,
    NonManifold         = 1u << 2u,
    DuplicateFace       = 1u << 3u,
    OppositeFace        = 1u << 4u,
    InconsistentWinding = 1u << 5u,
    Degenerate          = 1u << 6u
};

constexpr uint16_t surface_paint_facet_edge_flag_mask(PaintFacetEdgeFlag flag)
{
    return static_cast<uint16_t>(flag);
}

// One half-edge uses local parameter t in [0,1], directed from source face
// vertex edge_idx to vertex (edge_idx+1)%3. neighbor_facet/neighbor_edge are
// stable source-mesh identities, not physical slots. orientation_flip=true
// means neighbor_t=1-t; false means neighbor_t=t. manifold_flags carries the
// explicit classification above and is valid for the topology object's life.
struct PaintFacetEdgeRecord {
    uint32_t neighbor_facet = kSurfacePaintInvalidFacet;
    uint8_t  neighbor_edge = kSurfacePaintInvalidEdge;
    bool     orientation_flip = false;
    uint16_t manifold_flags = surface_paint_facet_edge_flag_mask(PaintFacetEdgeFlag::None);
};

bool surface_paint_facet_edge_has_flag(const PaintFacetEdgeRecord& edge, PaintFacetEdgeFlag flag);
bool surface_paint_facet_edge_is_traversable(const PaintFacetEdgeRecord& edge);

// Maps a finite canonical edge parameter to the reciprocal half-edge. Returns
// false for blocked records or t outside [0,1] and leaves out_neighbor_t
// unchanged on failure. This function is pure, allocation-free, and thread-safe.
bool surface_paint_map_facet_edge_parameter(
    const PaintFacetEdgeRecord& edge,
    double                      source_t,
    double&                     out_neighbor_t);

enum class PaintTopologyBuildResult : uint8_t {
    Success = 0,
    FacetCountOverflow,
    VertexCountOverflow,
    InvalidVertexIndex
};

const char* surface_paint_topology_build_result_name(PaintTopologyBuildResult result);

// Counts undirected edge classes and exceptional source faces. Fields ending in
// edge_count count undirected source edges unless explicitly named half_edge;
// group/pair/face fields use the entity named by the field. Non-manifold and
// duplicate inputs are valid diagnostic topology outputs, not build failures;
// their half-edges remain non-traversable and are counted here for callers that
// must report unsupported propagation. invalid_facet is set only on failure.
struct PaintTopologyBuildReport {
    uint64_t manifold_edge_count = 0u;
    uint64_t boundary_edge_count = 0u;
    uint64_t non_manifold_edge_count = 0u;
    uint64_t inconsistent_winding_edge_count = 0u;
    uint64_t duplicate_face_group_count = 0u;
    uint64_t opposite_face_pair_count = 0u;
    uint64_t degenerate_face_count = 0u;
    uint64_t degenerate_half_edge_count = 0u;
    uint64_t blocked_half_edge_count = 0u;
    uint32_t invalid_facet = kSurfacePaintInvalidFacet;
};

// Dense root topology only: memory is exactly three records per source facet
// and never scales with paint LOD or micro-cell count. The object owns its CPU
// records. edge()/facet() return borrowed pointers valid until replacement or
// destruction; callers must externally synchronize concurrent replacement.
class SurfacePaintFacetTopology {
public:
    // Returns the number of source facets represented by this immutable read
    // snapshot. Every represented facet owns exactly three edge records.
    size_t facet_count() const { return m_edges.size(); }

    // Return borrowed topology records, or nullptr for an invalid source ID.
    // Pointers remain valid until this object is rebuilt or destroyed. These
    // const queries require no GL context and may run concurrently with other
    // readers, but never concurrently with replacement of the same object.
    const std::array<PaintFacetEdgeRecord, kSurfacePaintFacetEdgeCount>* facet(uint32_t facet_id) const;
    const PaintFacetEdgeRecord* edge(uint32_t facet_id, uint8_t edge_id) const;

private:
    std::vector<std::array<PaintFacetEdgeRecord, kSurfacePaintFacetEdgeCount>> m_edges;

    friend PaintTopologyBuildResult surface_paint_build_facet_topology(
        const indexed_triangle_set&,
        SurfacePaintFacetTopology&,
        PaintTopologyBuildReport&);
};

// Builds a complete candidate before replacing out_topology. Invalid indices or
// size overflow leave the previous topology unchanged and identify the failure
// in out_report. The input is borrowed for the call; no coordinate-space or GL
// requirement exists because connectivity depends only on vertex indices.
// The caller owns mesh and both outputs; concurrent builds require distinct
// outputs or external synchronization. This runtime cache is tied to the
// caller's mesh revision and is neither serialized nor format-versioned.
PaintTopologyBuildResult surface_paint_build_facet_topology(
    const indexed_triangle_set& mesh,
    SurfacePaintFacetTopology&  out_topology,
    PaintTopologyBuildReport&   out_report);

// Half-open dyadic edge interval [index/2^level,(index+1)/2^level). Endpoints
// are exact integers in the canonical half-edge t domain. Level is bounded by
// kSurfacePaintMaxLevel so all common-denominator operations fit uint64_t.
struct PaintDyadicEdgeInterval {
    // Refinement depth in the logical edge partition, in [0,31].
    uint16_t level = 0u;

    // Zero-based interval ordinal in [0,2^level), measured along canonical t.
    uint64_t index = 0u;

    bool operator==(const PaintDyadicEdgeInterval& other) const
    {
        return level == other.level && index == other.index;
    }
    bool operator!=(const PaintDyadicEdgeInterval& other) const { return !(*this == other); }
};

bool surface_paint_dyadic_edge_interval_is_valid(const PaintDyadicEdgeInterval& interval);

// Tests positive-length overlap after exact promotion to a common dyadic
// denominator. Merely touching at one endpoint is not overlap.
bool surface_paint_dyadic_edge_intervals_overlap(
    const PaintDyadicEdgeInterval& lhs,
    const PaintDyadicEdgeInterval& rhs);

// ExactOverlap permits any supported level difference. SameLevel rejects a
// different target level. TwoToOneBalanced permits at most one level of
// difference, allowing callers to enforce a 2:1 boundary contract explicitly.
enum class PaintEdgeLodPolicy : uint8_t {
    ExactOverlap = 0,
    SameLevel,
    TwoToOneBalanced
};

enum class PaintEdgeMapResult : uint8_t {
    Success = 0,
    BlockedEdge,
    InvalidInterval,
    LodPolicyRejected,
    ResultLimitExceeded
};

const char* surface_paint_edge_map_result_name(PaintEdgeMapResult result);

// Maps source to every target-level interval with positive-length overlap on
// the reciprocal half-edge. Fine targets produce an ordered one-to-many list;
// coarse targets produce one containing interval. max_results is checked before
// allocation, and out_intervals remains unchanged on every failure. The function
// is CPU-only, deterministic, and safe for concurrent calls with distinct output.
PaintEdgeMapResult surface_paint_map_dyadic_edge_interval(
    const PaintFacetEdgeRecord&        edge,
    const PaintDyadicEdgeInterval&     source,
    uint16_t                           target_level,
    PaintEdgeLodPolicy                 lod_policy,
    size_t                             max_results,
    std::vector<PaintDyadicEdgeInterval>& out_intervals);

} // namespace Slic3r

#endif // slic3r_SurfacePaint_SurfacePaintTopology_hpp_
