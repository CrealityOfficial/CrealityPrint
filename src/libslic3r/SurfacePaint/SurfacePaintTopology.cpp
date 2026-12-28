#include "SurfacePaintTopology.hpp"

// Implements deterministic source-facet connectivity from indexed mesh
// identity. No floating-point position participates in adjacency, so extremely
// thin triangles and nearby disconnected sheets cannot change topology through
// tolerance choices. All exceptional edge classes are published as blocked
// records for later Shadow diagnostics; this module never performs traversal.

#include "libslic3r/TriangleMesh.hpp"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_reduce.h>
#include <tbb/parallel_sort.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <functional>
#include <limits>
#include <utility>
#include <vector>

namespace Slic3r {
namespace {

using FaceVertices = std::array<uint32_t, kSurfacePaintFacetEdgeCount>;

constexpr size_t kTopologyFacetGrainSize = 16u * 1024u;
constexpr size_t kTopologyHalfEdgeGrainSize =
    kTopologyFacetGrainSize * kSurfacePaintFacetEdgeCount;

struct EdgeKey {
    uint32_t low = 0u;
    uint32_t high = 0u;

    bool operator<(const EdgeKey& other) const
    {
        return low < other.low || (low == other.low && high < other.high);
    }

    bool operator==(const EdgeKey& other) const
    {
        return low == other.low && high == other.high;
    }
};

struct FaceKey {
    FaceVertices sorted_vertices{};

    bool operator<(const FaceKey& other) const
    {
        return sorted_vertices < other.sorted_vertices;
    }

    bool operator==(const FaceKey& other) const
    {
        return sorted_vertices == other.sorted_vertices;
    }
};

struct IndexedFace {
    FaceKey key;
    uint32_t facet = 0u;

    bool operator<(const IndexedFace& other) const
    {
        if (key < other.key)
            return true;
        if (other.key < key)
            return false;
        return facet < other.facet;
    }
};

// One compact sortable record replaces one std::map node plus its per-key
// vector allocation. Direction relative to the canonical low/high key is
// sufficient to recover reciprocal-edge orientation after grouping.
struct IndexedHalfEdge {
    EdgeKey key;
    uint32_t facet = kSurfacePaintInvalidFacet;
    uint8_t edge = kSurfacePaintInvalidEdge;
    bool from_low = false;

    bool valid() const { return facet != kSurfacePaintInvalidFacet; }

    bool operator<(const IndexedHalfEdge& other) const
    {
        if (valid() != other.valid())
            return valid();
        if (!valid())
            return false;
        if (key < other.key)
            return true;
        if (other.key < key)
            return false;
        return facet < other.facet ||
               (facet == other.facet && edge < other.edge);
    }
};

struct EdgeClassCounts {
    uint64_t manifold = 0u;
    uint64_t boundary = 0u;
    uint64_t non_manifold = 0u;
    uint64_t inconsistent_winding = 0u;
};

EdgeClassCounts operator+(const EdgeClassCounts& lhs, const EdgeClassCounts& rhs)
{
    return {
        lhs.manifold + rhs.manifold,
        lhs.boundary + rhs.boundary,
        lhs.non_manifold + rhs.non_manifold,
        lhs.inconsistent_winding + rhs.inconsistent_winding
    };
}

void atomic_min(std::atomic<uint32_t>& target, uint32_t value)
{
    uint32_t current = target.load(std::memory_order_relaxed);
    while (value < current &&
           !target.compare_exchange_weak(
               current, value, std::memory_order_relaxed,
               std::memory_order_relaxed)) {
    }
}

void add_flag(PaintFacetEdgeRecord& record, PaintFacetEdgeFlag flag)
{
    record.manifold_flags |= surface_paint_facet_edge_flag_mask(flag);
}

bool opposite_winding(const FaceVertices& lhs, const FaceVertices& rhs)
{
    for (size_t shift = 0u; shift < kSurfacePaintFacetEdgeCount; ++shift) {
        if (rhs[shift] == lhs[0] &&
            rhs[(shift + 1u) % kSurfacePaintFacetEdgeCount] == lhs[2] &&
            rhs[(shift + 2u) % kSurfacePaintFacetEdgeCount] == lhs[1])
            return true;
    }
    return false;
}

bool face_is_index_degenerate(const FaceVertices& face)
{
    return face[0] == face[1] || face[1] == face[2] || face[2] == face[0];
}

bool lod_policy_accepts(
    uint16_t source_level,
    uint16_t target_level,
    PaintEdgeLodPolicy policy)
{
    switch (policy) {
    case PaintEdgeLodPolicy::ExactOverlap:
        return true;
    case PaintEdgeLodPolicy::SameLevel:
        return source_level == target_level;
    case PaintEdgeLodPolicy::TwoToOneBalanced:
        return source_level > target_level ?
            source_level - target_level <= 1u :
            target_level - source_level <= 1u;
    }
    return false;
}

} // namespace

bool surface_paint_facet_edge_has_flag(
    const PaintFacetEdgeRecord& edge,
    PaintFacetEdgeFlag flag)
{
    return (edge.manifold_flags & surface_paint_facet_edge_flag_mask(flag)) != 0u;
}

bool surface_paint_facet_edge_is_traversable(const PaintFacetEdgeRecord& edge)
{
    return surface_paint_facet_edge_has_flag(
               edge, PaintFacetEdgeFlag::Manifold) &&
           edge.neighbor_facet != kSurfacePaintInvalidFacet &&
           edge.neighbor_edge < kSurfacePaintFacetEdgeCount &&
           !surface_paint_facet_edge_has_flag(
               edge, PaintFacetEdgeFlag::NonManifold) &&
           !surface_paint_facet_edge_has_flag(
               edge, PaintFacetEdgeFlag::DuplicateFace) &&
           !surface_paint_facet_edge_has_flag(
               edge, PaintFacetEdgeFlag::OppositeFace) &&
           !surface_paint_facet_edge_has_flag(
               edge, PaintFacetEdgeFlag::Degenerate);
}

bool surface_paint_map_facet_edge_parameter(
    const PaintFacetEdgeRecord& edge,
    double                      source_t,
    double&                     out_neighbor_t)
{
    if (!surface_paint_facet_edge_is_traversable(edge) ||
        !std::isfinite(source_t) || source_t < 0.0 || source_t > 1.0)
        return false;
    out_neighbor_t = edge.orientation_flip ? 1.0 - source_t : source_t;
    return true;
}

const char* surface_paint_topology_build_result_name(
    PaintTopologyBuildResult result)
{
    switch (result) {
    case PaintTopologyBuildResult::Success: return "success";
    case PaintTopologyBuildResult::FacetCountOverflow:
        return "facet_count_overflow";
    case PaintTopologyBuildResult::VertexCountOverflow:
        return "vertex_count_overflow";
    case PaintTopologyBuildResult::InvalidVertexIndex:
        return "invalid_vertex_index";
    }
    return "unknown";
}

const std::array<PaintFacetEdgeRecord, kSurfacePaintFacetEdgeCount>*
SurfacePaintFacetTopology::facet(uint32_t facet_id) const
{
    return static_cast<size_t>(facet_id) < m_edges.size() ?
        &m_edges[facet_id] : nullptr;
}

const PaintFacetEdgeRecord* SurfacePaintFacetTopology::edge(
    uint32_t facet_id,
    uint8_t edge_id) const
{
    const auto* facet_record = facet(facet_id);
    return facet_record != nullptr && edge_id < kSurfacePaintFacetEdgeCount ?
        &(*facet_record)[edge_id] : nullptr;
}

PaintTopologyBuildResult surface_paint_build_facet_topology(
    const indexed_triangle_set& mesh,
    SurfacePaintFacetTopology&  out_topology,
    PaintTopologyBuildReport&   out_report)
{
    PaintTopologyBuildReport report;
    if (mesh.indices.size() >
        static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
        out_report = report;
        return PaintTopologyBuildResult::FacetCountOverflow;
    }
    if (mesh.vertices.size() >
        static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
        out_report = report;
        return PaintTopologyBuildResult::VertexCountOverflow;
    }

    const size_t facet_count = mesh.indices.size();
    std::vector<FaceVertices> faces(facet_count);
    std::atomic<uint32_t> invalid_facet{kSurfacePaintInvalidFacet};
    tbb::parallel_for(
        tbb::blocked_range<size_t>(
            0u, facet_count, kTopologyFacetGrainSize),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t facet_idx = range.begin();
                 facet_idx < range.end(); ++facet_idx) {
                for (size_t corner = 0u;
                     corner < kSurfacePaintFacetEdgeCount; ++corner) {
                    const int vertex =
                        mesh.indices[facet_idx][static_cast<int>(corner)];
                    if (vertex < 0 ||
                        static_cast<size_t>(vertex) >= mesh.vertices.size()) {
                        atomic_min(
                            invalid_facet,
                            static_cast<uint32_t>(facet_idx));
                        break;
                    }
                    faces[facet_idx][corner] =
                        static_cast<uint32_t>(vertex);
                }
            }
        });
    report.invalid_facet = invalid_facet.load(std::memory_order_relaxed);
    if (report.invalid_facet != kSurfacePaintInvalidFacet) {
        out_report = report;
        return PaintTopologyBuildResult::InvalidVertexIndex;
    }

    SurfacePaintFacetTopology candidate;
    candidate.m_edges.resize(facet_count);

    // Sort a compact deterministic face-key array instead of building millions
    // of individually allocated std::map nodes. The facet-id tie-break preserves
    // the original input order within every duplicate group.
    std::vector<IndexedFace> indexed_faces(facet_count);
    tbb::parallel_for(
        tbb::blocked_range<size_t>(
            0u, facet_count, kTopologyFacetGrainSize),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t facet_idx = range.begin();
                 facet_idx < range.end(); ++facet_idx) {
                IndexedFace& indexed = indexed_faces[facet_idx];
                indexed.key.sorted_vertices = faces[facet_idx];
                std::sort(
                    indexed.key.sorted_vertices.begin(),
                    indexed.key.sorted_vertices.end());
                indexed.facet = static_cast<uint32_t>(facet_idx);
            }
        });
    tbb::parallel_sort(indexed_faces.begin(), indexed_faces.end());

    // Duplicate classification is face-wide and is completed before edges are
    // paired. This prevents coincident same/opposite faces from masquerading as
    // ordinary two-manifold adjacency merely because each edge has two users.
    for (size_t group_begin = 0u; group_begin < indexed_faces.size();) {
        size_t group_end = group_begin + 1u;
        while (group_end < indexed_faces.size() &&
               indexed_faces[group_begin].key ==
                   indexed_faces[group_end].key)
            ++group_end;
        if (group_end - group_begin >= 2u) {
            ++report.duplicate_face_group_count;
            for (size_t idx = group_begin; idx < group_end; ++idx) {
                const uint32_t facet_idx = indexed_faces[idx].facet;
                for (PaintFacetEdgeRecord& record :
                     candidate.m_edges[facet_idx])
                    add_flag(record, PaintFacetEdgeFlag::DuplicateFace);
            }

            for (size_t lhs_idx = group_begin;
                 lhs_idx < group_end; ++lhs_idx) {
                for (size_t rhs_idx = lhs_idx + 1u;
                     rhs_idx < group_end; ++rhs_idx) {
                    const uint32_t lhs = indexed_faces[lhs_idx].facet;
                    const uint32_t rhs = indexed_faces[rhs_idx].facet;
                    if (!opposite_winding(faces[lhs], faces[rhs]))
                        continue;
                    ++report.opposite_face_pair_count;
                    for (PaintFacetEdgeRecord& record :
                         candidate.m_edges[lhs])
                        add_flag(record, PaintFacetEdgeFlag::OppositeFace);
                    for (PaintFacetEdgeRecord& record :
                         candidate.m_edges[rhs])
                        add_flag(record, PaintFacetEdgeFlag::OppositeFace);
                }
            }
        }
        group_begin = group_end;
    }
    std::vector<IndexedFace>().swap(indexed_faces);

    if (facet_count >
        std::numeric_limits<size_t>::max() /
            kSurfacePaintFacetEdgeCount) {
        out_report = report;
        return PaintTopologyBuildResult::FacetCountOverflow;
    }
    std::vector<IndexedHalfEdge> incidence(
        facet_count * kSurfacePaintFacetEdgeCount);

    const uint64_t degenerate_face_count = tbb::parallel_reduce(
        tbb::blocked_range<size_t>(
            0u, facet_count, kTopologyFacetGrainSize),
        uint64_t{0u},
        [&](const tbb::blocked_range<size_t>& range,
            uint64_t local_degenerate_count) {
            for (size_t facet_idx = range.begin();
                 facet_idx < range.end(); ++facet_idx) {
                const FaceVertices& face = faces[facet_idx];
                if (face_is_index_degenerate(face)) {
                    ++local_degenerate_count;
                    for (PaintFacetEdgeRecord& record :
                         candidate.m_edges[facet_idx])
                        add_flag(record, PaintFacetEdgeFlag::Degenerate);
                    continue;
                }

                for (uint8_t edge_idx = 0u;
                     edge_idx < kSurfacePaintFacetEdgeCount; ++edge_idx) {
                    const uint32_t from = face[edge_idx];
                    const uint32_t to =
                        face[(edge_idx + 1u) %
                             kSurfacePaintFacetEdgeCount];
                    IndexedHalfEdge& half_edge =
                        incidence[
                            facet_idx * kSurfacePaintFacetEdgeCount +
                            edge_idx];
                    half_edge.key = {
                        std::min(from, to),
                        std::max(from, to)
                    };
                    half_edge.facet = static_cast<uint32_t>(facet_idx);
                    half_edge.edge = edge_idx;
                    half_edge.from_low = from == half_edge.key.low;
                }
            }
            return local_degenerate_count;
        },
        std::plus<uint64_t>());
    report.degenerate_face_count = degenerate_face_count;
    report.degenerate_half_edge_count =
        degenerate_face_count * kSurfacePaintFacetEdgeCount;

    // All orientation information needed by the edge grouping is now stored in
    // incidence. Release the full face copy before sorting the much larger
    // half-edge array to keep peak memory bounded.
    std::vector<FaceVertices>().swap(faces);
    tbb::parallel_sort(incidence.begin(), incidence.end());

    size_t valid_incidence_count = incidence.size();
    while (valid_incidence_count > 0u &&
           !incidence[valid_incidence_count - 1u].valid())
        --valid_incidence_count;

    const EdgeClassCounts edge_counts = tbb::parallel_reduce(
        tbb::blocked_range<size_t>(
            0u, valid_incidence_count, kTopologyHalfEdgeGrainSize),
        EdgeClassCounts{},
        [&](const tbb::blocked_range<size_t>& range,
            EdgeClassCounts local_counts) {
            size_t group_begin = range.begin();

            // A TBB partition may begin in the middle of an edge class. The
            // partition owning the class start processes the whole class; all
            // later partitions skip its remainder.
            if (group_begin > 0u &&
                incidence[group_begin - 1u].key ==
                    incidence[group_begin].key) {
                const EdgeKey partial_key = incidence[group_begin].key;
                while (group_begin < valid_incidence_count &&
                       incidence[group_begin].key == partial_key)
                    ++group_begin;
            }

            while (group_begin < range.end()) {
                size_t group_end = group_begin + 1u;
                while (group_end < valid_incidence_count &&
                       incidence[group_end].key ==
                           incidence[group_begin].key)
                    ++group_end;

                const size_t user_count = group_end - group_begin;
                if (user_count == 1u) {
                    ++local_counts.boundary;
                    const IndexedHalfEdge& user =
                        incidence[group_begin];
                    add_flag(
                        candidate.m_edges[user.facet][user.edge],
                        PaintFacetEdgeFlag::Boundary);
                    group_begin = group_end;
                    continue;
                }
                if (user_count > 2u) {
                    ++local_counts.non_manifold;
                    for (size_t idx = group_begin;
                         idx < group_end; ++idx) {
                        const IndexedHalfEdge& user = incidence[idx];
                        add_flag(
                            candidate.m_edges[user.facet][user.edge],
                            PaintFacetEdgeFlag::NonManifold);
                    }
                    group_begin = group_end;
                    continue;
                }

                const IndexedHalfEdge& first_user =
                    incidence[group_begin];
                const IndexedHalfEdge& second_user =
                    incidence[group_begin + 1u];
                PaintFacetEdgeRecord& first =
                    candidate.m_edges[first_user.facet][first_user.edge];
                PaintFacetEdgeRecord& second =
                    candidate.m_edges[second_user.facet][second_user.edge];
                if (surface_paint_facet_edge_has_flag(
                        first, PaintFacetEdgeFlag::DuplicateFace) ||
                    surface_paint_facet_edge_has_flag(
                        second, PaintFacetEdgeFlag::DuplicateFace)) {
                    group_begin = group_end;
                    continue;
                }

                const bool orientation_flip =
                    first_user.from_low != second_user.from_low;
                first.neighbor_facet = second_user.facet;
                first.neighbor_edge = second_user.edge;
                first.orientation_flip = orientation_flip;
                second.neighbor_facet = first_user.facet;
                second.neighbor_edge = first_user.edge;
                second.orientation_flip = orientation_flip;
                add_flag(first, PaintFacetEdgeFlag::Manifold);
                add_flag(second, PaintFacetEdgeFlag::Manifold);
                ++local_counts.manifold;
                if (!orientation_flip) {
                    add_flag(
                        first, PaintFacetEdgeFlag::InconsistentWinding);
                    add_flag(
                        second, PaintFacetEdgeFlag::InconsistentWinding);
                    ++local_counts.inconsistent_winding;
                }

                group_begin = group_end;
            }
            return local_counts;
        },
        [](const EdgeClassCounts& lhs, const EdgeClassCounts& rhs) {
            return lhs + rhs;
        });

    report.manifold_edge_count = edge_counts.manifold;
    report.boundary_edge_count = edge_counts.boundary;
    report.non_manifold_edge_count = edge_counts.non_manifold;
    report.inconsistent_winding_edge_count =
        edge_counts.inconsistent_winding;

    std::vector<IndexedHalfEdge>().swap(incidence);
    report.blocked_half_edge_count = tbb::parallel_reduce(
        tbb::blocked_range<size_t>(
            0u, candidate.m_edges.size(), kTopologyFacetGrainSize),
        uint64_t{0u},
        [&](const tbb::blocked_range<size_t>& range,
            uint64_t local_blocked_count) {
            for (size_t facet_idx = range.begin();
                 facet_idx < range.end(); ++facet_idx) {
                for (const PaintFacetEdgeRecord& record :
                     candidate.m_edges[facet_idx]) {
                    if (!surface_paint_facet_edge_is_traversable(record))
                        ++local_blocked_count;
                }
            }
            return local_blocked_count;
        },
        std::plus<uint64_t>());

    out_topology = std::move(candidate);
    out_report = report;
    return PaintTopologyBuildResult::Success;
}

bool surface_paint_dyadic_edge_interval_is_valid(
    const PaintDyadicEdgeInterval& interval)
{
    return interval.level <= kSurfacePaintMaxLevel &&
           interval.index < (uint64_t{1u} << interval.level);
}

bool surface_paint_dyadic_edge_intervals_overlap(
    const PaintDyadicEdgeInterval& lhs,
    const PaintDyadicEdgeInterval& rhs)
{
    if (!surface_paint_dyadic_edge_interval_is_valid(lhs) ||
        !surface_paint_dyadic_edge_interval_is_valid(rhs))
        return false;
    const uint16_t common_level = std::max(lhs.level, rhs.level);
    const uint64_t lhs_start =
        lhs.index << (common_level - lhs.level);
    const uint64_t lhs_end =
        (lhs.index + 1u) << (common_level - lhs.level);
    const uint64_t rhs_start =
        rhs.index << (common_level - rhs.level);
    const uint64_t rhs_end =
        (rhs.index + 1u) << (common_level - rhs.level);
    return lhs_start < rhs_end && rhs_start < lhs_end;
}

const char* surface_paint_edge_map_result_name(PaintEdgeMapResult result)
{
    switch (result) {
    case PaintEdgeMapResult::Success: return "success";
    case PaintEdgeMapResult::BlockedEdge: return "blocked_edge";
    case PaintEdgeMapResult::InvalidInterval: return "invalid_interval";
    case PaintEdgeMapResult::LodPolicyRejected:
        return "lod_policy_rejected";
    case PaintEdgeMapResult::ResultLimitExceeded:
        return "result_limit_exceeded";
    }
    return "unknown";
}

PaintEdgeMapResult surface_paint_map_dyadic_edge_interval(
    const PaintFacetEdgeRecord&        edge,
    const PaintDyadicEdgeInterval&     source,
    uint16_t                           target_level,
    PaintEdgeLodPolicy                 lod_policy,
    size_t                             max_results,
    std::vector<PaintDyadicEdgeInterval>& out_intervals)
{
    if (!surface_paint_facet_edge_is_traversable(edge))
        return PaintEdgeMapResult::BlockedEdge;
    if (!surface_paint_dyadic_edge_interval_is_valid(source) ||
        target_level > kSurfacePaintMaxLevel)
        return PaintEdgeMapResult::InvalidInterval;
    if (!lod_policy_accepts(source.level, target_level, lod_policy))
        return PaintEdgeMapResult::LodPolicyRejected;

    const uint64_t source_count = uint64_t{1u} << source.level;
    const uint64_t mapped_source_index = edge.orientation_flip ?
        source_count - 1u - source.index : source.index;
    const uint16_t finer_delta = target_level > source.level ?
        target_level - source.level : 0u;
    const uint64_t result_count = target_level > source.level ?
        uint64_t{1u} << finer_delta : 1u;
    if (result_count > max_results ||
        result_count >
            static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
        return PaintEdgeMapResult::ResultLimitExceeded;

    std::vector<PaintDyadicEdgeInterval> candidate;
    candidate.reserve(static_cast<size_t>(result_count));
    if (target_level >= source.level) {
        const uint64_t first = mapped_source_index << finer_delta;
        for (uint64_t offset = 0u; offset < result_count; ++offset)
            candidate.push_back({target_level, first + offset});
    } else {
        candidate.push_back({
            target_level,
            mapped_source_index >> (source.level - target_level)
        });
    }

    out_intervals = std::move(candidate);
    return PaintEdgeMapResult::Success;
}

} // namespace Slic3r
