#include "Voronoi.hpp"

#include <boost/log/trivial.hpp>
#include <cassert>
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <type_traits>

#include "libslic3r/Arachne/utils/PolygonsSegmentIndex.hpp"
#include "libslic3r/Geometry/VoronoiUtils.hpp"
#include "libslic3r/Geometry/VoronoiUtilsCgal.hpp"
#include "libslic3r/MultiMaterialSegmentation.hpp"
#include "libslic3r/Line.hpp"

namespace Slic3r::Geometry {

namespace {

class InvalidVoronoiTopology : public std::runtime_error
{
public:
    explicit InvalidVoronoiTopology(const char *reason) :
        std::runtime_error(std::string("Invalid Voronoi half-edge topology: ") + reason) {}
};

// Finalization adapted from Boost.Polygon voronoi_diagram.hpp.
// Copyright Andrii Sydorchuk 2010-2012. Distributed under the Boost Software
// License, Version 1.0 (https://www.boost.org/LICENSE_1_0.txt).
// Retain Boost's geometry and source indices without unbounded ring walks.
class BoundedVoronoiDiagram : public boost::polygon::voronoi_diagram<double>
{
    template<class T> static size_t index_of(const T *pointer, const std::vector<T> &items)
    {
        const auto address = reinterpret_cast<std::uintptr_t>(pointer);
        const auto first = reinterpret_cast<std::uintptr_t>(items.data());
        if (!pointer || address < first || (address - first) % sizeof(T) != 0 ||
            (address - first) / sizeof(T) >= items.size())
            throw InvalidVoronoiTopology("pointer outside diagram storage");
        return (address - first) / sizeof(T);
    }

    edge_type *checked(edge_type *edge)
    {
        index_of(edge, edges());
        return edge;
    }

    const edge_type *checked(const edge_type *edge) const
    {
        index_of(edge, edges());
        return edge;
    }

    edge_type *rot_next(edge_type *edge)
    {
        return checked(checked(checked(edge)->prev())->twin());
    }

    edge_type *rot_prev(edge_type *edge)
    {
        return checked(checked(checked(edge)->twin())->next());
    }

    void remove_degenerate_edge(edge_type *edge)
    {
        vertex_type *vertex = edge->vertex0();
        edge_type *twin = checked(edge->twin());
        edge_type *updated = rot_next(twin);
        size_t remaining = num_edges();
        while (updated != twin) {
            if (remaining-- == 0)
                throw InvalidVoronoiTopology("degenerate-edge rotation does not close");
            updated->vertex0(vertex);
            updated = rot_next(updated);
        }
        edge_type *edge1_prev = rot_prev(edge);
        edge_type *edge1_next = rot_next(edge);
        edge_type *edge2_prev = rot_prev(twin);
        edge_type *edge2_next = rot_next(twin);
        checked(edge1_next->twin())->next(edge2_prev);
        edge2_prev->prev(checked(edge1_next->twin()));
        edge1_prev->prev(checked(edge2_next->twin()));
        checked(edge2_next->twin())->next(edge1_prev);
    }

    void validate_topology()
    {
        // Later geometry checks traverse both kinds of ring. Validate both
        // partitions before exposing a completed diagram to those algorithms.
        for (const edge_type &edge : edges()) {
            const edge_type *twin = checked(edge.twin());
            const edge_type *next = checked(edge.next());
            const edge_type *prev = checked(edge.prev());
            index_of(edge.cell(), cells());
            if (edge.vertex0())
                index_of(edge.vertex0(), vertices());
            if (twin->twin() != &edge || next->prev() != &edge || prev->next() != &edge)
                throw InvalidVoronoiTopology("non-reciprocal twin/next/prev");
        }
        std::vector<bool> visited(num_edges(), false);
        for (const cell_type &cell : cells()) {
            if (!cell.incident_edge())
                continue;
            const edge_type *start = checked(cell.incident_edge());
            const edge_type *edge = start;
            do {
                const size_t index = index_of(edge, edges());
                if (visited[index] || edge->cell() != &cell)
                    throw InvalidVoronoiTopology("cell ring is disconnected or enters another cell");
                visited[index] = true;
                edge = edge->next();
            } while (edge != start);
        }
        if (std::find(visited.begin(), visited.end(), false) != visited.end())
            throw InvalidVoronoiTopology("edge is absent from its cell ring");

        std::fill(visited.begin(), visited.end(), false);
        for (const vertex_type &vertex : vertices()) {
            const edge_type *start = checked(vertex.incident_edge());
            const edge_type *edge = start;
            do {
                const size_t index = index_of(edge, edges());
                if (visited[index] || edge->vertex0() != &vertex)
                    throw InvalidVoronoiTopology("vertex ring is disconnected or enters another vertex");
                visited[index] = true;
                edge = edge->rot_next();
            } while (edge != start);
        }
        for (size_t index = 0; index < num_edges(); ++index)
            if (edges()[index].vertex0() && !visited[index])
                throw InvalidVoronoiTopology("edge is absent from its vertex ring");
    }

public:
    // Boost's builder is templated on the concrete diagram type. This replaces
    // its non-virtual _build without modifying the dependency.
    void _build()
    {
        auto &all_edges = const_cast<edge_container_type &>(edges());
        auto &all_vertices = const_cast<vertex_container_type &>(vertices());
        auto &all_cells = const_cast<cell_container_type &>(cells());
        if (all_edges.size() % 2 != 0)
            throw InvalidVoronoiTopology("odd half-edge count");
        for (const edge_type &edge : all_edges) {
            if (checked(edge.twin())->twin() != &edge)
                throw InvalidVoronoiTopology("non-reciprocal twin before finalization");
            index_of(edge.cell(), all_cells);
            if (edge.vertex0())
                index_of(edge.vertex0(), all_vertices);
            if (edge.next())
                checked(edge.next());
            if (edge.prev())
                checked(edge.prev());
        }
        boost::polygon::voronoi_diagram_traits<double>::vertex_equality_predicate_type vertices_equal;
        auto last_edge = all_edges.begin();
        for (auto it = all_edges.begin(); it != all_edges.end(); it += 2) {
            const vertex_type *v1 = it->vertex0();
            const vertex_type *v2 = checked(it->twin())->vertex0();
            if (v1 && v2 && vertices_equal(*v1, *v2)) {
                remove_degenerate_edge(&*it);
            } else {
                if (it != last_edge) {
                    edge_type *e1 = &(*last_edge = *it);
                    edge_type *e2 = &(*(last_edge + 1) = *(it + 1));
                    e1->twin(e2);
                    e2->twin(e1);
                    if (e1->prev()) {
                        checked(e1->prev())->next(e1);
                        checked(e2->next())->prev(e2);
                    }
                    if (e2->prev()) {
                        checked(e1->next())->prev(e1);
                        checked(e2->prev())->next(e2);
                    }
                }
                last_edge += 2;
            }
        }
        all_edges.erase(last_edge, all_edges.end());

        for (cell_type &cell : all_cells)
            cell.incident_edge(nullptr);
        for (vertex_type &vertex : all_vertices)
            vertex.incident_edge(nullptr);
        for (edge_type &edge : all_edges) {
            edge.cell()->incident_edge(&edge);
            if (edge.vertex0())
                edge.vertex0()->incident_edge(&edge);
        }

        // Remap each edge by its old vertex index. A damaged rot_next ring can
        // cycle without returning to its starting edge during compaction.
        std::vector<size_t> vertex_remap(all_vertices.size(), size_t(-1));
        size_t kept_vertices = 0;
        for (size_t index = 0; index < all_vertices.size(); ++index) {
            if (all_vertices[index].incident_edge()) {
                vertex_remap[index] = kept_vertices;
                if (index != kept_vertices)
                    all_vertices[kept_vertices] = all_vertices[index];
                ++kept_vertices;
            }
        }
        for (edge_type &edge : all_edges) {
            if (edge.vertex0()) {
                const size_t mapped = vertex_remap[index_of(edge.vertex0(), all_vertices)];
                if (mapped == size_t(-1))
                    throw InvalidVoronoiTopology("live vertex was removed during compaction");
                edge.vertex0(&all_vertices[mapped]);
            }
        }
        all_vertices.erase(all_vertices.begin() + kept_vertices, all_vertices.end());

        if (all_vertices.empty()) {
            if (!all_edges.empty()) {
                edge_type *edge1 = &all_edges.front();
                edge1->next(edge1);
                edge1->prev(edge1);
                edge1 = &all_edges[1];
                for (size_t index = 2; index < all_edges.size(); index += 2) {
                    edge_type *edge2 = &all_edges[index];
                    edge1->next(edge2);
                    edge1->prev(edge2);
                    edge2->next(edge1);
                    edge2->prev(edge1);
                    edge1 = &all_edges[index + 1];
                }
                edge1->next(edge1);
                edge1->prev(edge1);
            }
        } else {
            for (cell_type &cell : all_cells) {
                if (cell.is_degenerate())
                    continue;
                edge_type *left = checked(cell.incident_edge());
                size_t remaining = all_edges.size();
                while (left->prev()) {
                    if (remaining-- == 0)
                        throw InvalidVoronoiTopology("infinite-edge previous ring does not close");
                    left = checked(left->prev());
                    if (left == cell.incident_edge())
                        break;
                }
                if (left->prev())
                    continue;
                edge_type *right = checked(cell.incident_edge());
                remaining = all_edges.size();
                while (right->next()) {
                    if (remaining-- == 0)
                        throw InvalidVoronoiTopology("infinite-edge next ring does not close");
                    right = checked(right->next());
                }
                left->prev(right);
                right->next(left);
            }
        }
        validate_topology();
    }
};

// Vector swaps retain every cell/vertex/edge address, so the complete graph
// can be adopted without copying or leaving the normal diagram in local mode.
void swap_voronoi_storage(boost::polygon::voronoi_diagram<double> &left,
                          boost::polygon::voronoi_diagram<double> &right)
{
    using Diagram = boost::polygon::voronoi_diagram<double>;
    const_cast<Diagram::cell_container_type &>(left.cells()).swap(
        const_cast<Diagram::cell_container_type &>(right.cells()));
    const_cast<Diagram::vertex_container_type &>(left.vertices()).swap(
        const_cast<Diagram::vertex_container_type &>(right.vertices()));
    const_cast<Diagram::edge_container_type &>(left.edges()).swap(
        const_cast<Diagram::edge_container_type &>(right.edges()));
}

} // namespace

using PolygonsSegmentIndexConstIt = std::vector<Arachne::PolygonsSegmentIndex>::const_iterator;
using LinesIt                     = Lines::iterator;
using ColoredLinesConstIt         = ColoredLines::const_iterator;

// Explicit template instantiation.
template void VoronoiDiagram::construct_voronoi(LinesIt, LinesIt, bool);
template void VoronoiDiagram::construct_voronoi(ColoredLinesConstIt, ColoredLinesConstIt, bool);
template void VoronoiDiagram::construct_voronoi(PolygonsSegmentIndexConstIt, PolygonsSegmentIndexConstIt, bool);

template<typename SegmentIterator>
typename boost::polygon::enable_if<
    typename boost::polygon::gtl_if<typename boost::polygon::is_segment_concept<
        typename boost::polygon::geometry_concept<typename std::iterator_traits<SegmentIterator>::value_type>::type>::type>::type,
    void>::type
VoronoiDiagram::construct_voronoi(const SegmentIterator segment_begin, const SegmentIterator segment_end, const bool try_to_repair_if_needed) {
    clear();
    BoundedVoronoiDiagram original;
    bool original_complete = false;
    try {
        boost::polygon::construct_voronoi(segment_begin, segment_end, &original);
        swap_voronoi_storage(m_voronoi_diagram, original);
        original_complete = true;
    } catch (const InvalidVoronoiTopology &error) {
        BOOST_LOG_TRIVIAL(warning) << error.what() << "; initial input, segments="
                                   << std::distance(segment_begin, segment_end)
                                   << ", repair=" << try_to_repair_if_needed;
        if (!try_to_repair_if_needed)
            throw;
    }
    if (try_to_repair_if_needed) {
        m_issue_type = original_complete ? detect_known_issues(*this, segment_begin, segment_end) : IssueType::UNKNOWN;
        if (m_issue_type != IssueType::NO_ISSUE_DETECTED) {
            if (m_issue_type == IssueType::MISSING_VORONOI_VERTEX) {
                BOOST_LOG_TRIVIAL(warning) << "Detected missing Voronoi vertex, input polygons will be rotated back and forth.";
            } else if (m_issue_type == IssueType::NON_PLANAR_VORONOI_DIAGRAM) {
                BOOST_LOG_TRIVIAL(warning) << "Detected non-planar Voronoi diagram, input polygons will be rotated back and forth.";
            } else if (m_issue_type == IssueType::VORONOI_EDGE_INTERSECTING_INPUT_SEGMENT) {
                BOOST_LOG_TRIVIAL(warning) << "Detected Voronoi edge intersecting input segment, input polygons will be rotated back and forth.";
            } else if (m_issue_type == IssueType::FINITE_EDGE_WITH_NON_FINITE_VERTEX) {
                BOOST_LOG_TRIVIAL(warning) << "Detected finite Voronoi vertex with non finite vertex, input polygons will be rotated back and forth.";
            } else if (m_issue_type == IssueType::PARABOLIC_VORONOI_EDGE_WITHOUT_FOCUS_POINT) {
                BOOST_LOG_TRIVIAL(warning) << "Detected parabolic Voronoi edges without focus point, input polygons will be rotated back and forth.";
            } else {
                BOOST_LOG_TRIVIAL(error) << "Detected unknown Voronoi diagram issue, input polygons will be rotated back and forth.";
            }

            m_issue_type = try_to_repair_degenerated_voronoi_diagram(segment_begin, segment_end);
            if constexpr (std::is_same_v<SegmentIterator, ColoredLinesConstIt>) {
                // The standard rotations cover only 16-36 degrees. Change the sweep
                // direction and integer rounding only if every diagram was incomplete.
                if (!original_complete && !m_is_modified) {
                    for (double angle : {-PI / 6, -PI / 3, PI / 3, -PI / 11, PI * 5 / 12, -PI * 5 / 12}) {
                        m_issue_type = try_to_repair_degenerated_voronoi_diagram_by_rotation(segment_begin, segment_end, angle);
                        if (m_issue_type == IssueType::NO_ISSUE_DETECTED)
                            break;
                    }
                }
            }
            if (m_issue_type != IssueType::NO_ISSUE_DETECTED) {
                if (m_issue_type == IssueType::MISSING_VORONOI_VERTEX) {
                    BOOST_LOG_TRIVIAL(error) << "Detected missing Voronoi vertex even after the rotation of input.";
                } else if (m_issue_type == IssueType::NON_PLANAR_VORONOI_DIAGRAM) {
                    BOOST_LOG_TRIVIAL(error) << "Detected non-planar Voronoi diagram even after the rotation of input.";
                } else if (m_issue_type == IssueType::VORONOI_EDGE_INTERSECTING_INPUT_SEGMENT) {
                    BOOST_LOG_TRIVIAL(error) << "Detected Voronoi edge intersecting input segment even after the rotation of input.";
                } else if (m_issue_type == IssueType::FINITE_EDGE_WITH_NON_FINITE_VERTEX) {
                    BOOST_LOG_TRIVIAL(error) << "Detected finite Voronoi vertex with non finite vertex even after the rotation of input.";
                } else if (m_issue_type == IssueType::PARABOLIC_VORONOI_EDGE_WITHOUT_FOCUS_POINT) {
                    BOOST_LOG_TRIVIAL(error) << "Detected parabolic Voronoi edges without focus point even after the rotation of input.";
                } else {
                    BOOST_LOG_TRIVIAL(error) << "Detected unknown Voronoi diagram issue even after the rotation of input.";
                }

                m_state = State::REPAIR_UNSUCCESSFUL;
                // No unfinished builder output may be exposed as a fallback.
                // A complete original/earlier rotated candidate remains usable
                // with the same repair-unsuccessful state as before.
                if (!original_complete && !m_is_modified)
                    throw InvalidVoronoiTopology("no complete diagram after repair");
            } else {
                m_state = State::REPAIR_SUCCESSFUL;
            }
        } else {
            m_state      = State::REPAIR_NOT_NEEDED;
            m_issue_type = IssueType::NO_ISSUE_DETECTED;
        }
    } else {
        m_state      = State::UNKNOWN;
        m_issue_type = IssueType::UNKNOWN;
    }
}

void VoronoiDiagram::clear()
{
    if (m_is_modified) {
        m_vertices.clear();
        m_edges.clear();
        m_cells.clear();
        m_is_modified = false;
    } else {
        m_voronoi_diagram.clear();
    }

    m_state      = State::UNKNOWN;
    m_issue_type = IssueType::UNKNOWN;
}

void VoronoiDiagram::copy_to_local(voronoi_diagram_type &voronoi_diagram) {
    m_edges.clear();
    m_cells.clear();
    m_vertices.clear();

    // Copy Voronoi edges.
    m_edges.reserve(voronoi_diagram.num_edges());
    for (const edge_type &edge : voronoi_diagram.edges()) {
        m_edges.emplace_back(edge.is_linear(), edge.is_primary());
        m_edges.back().color(edge.color());
    }

    // Copy Voronoi cells.
    m_cells.reserve(voronoi_diagram.num_cells());
    for (const cell_type &cell : voronoi_diagram.cells()) {
        m_cells.emplace_back(cell.source_index(), cell.source_category());
        m_cells.back().color(cell.color());

        if (cell.incident_edge()) {
            size_t incident_edge_idx = cell.incident_edge() - voronoi_diagram.edges().data();
            m_cells.back().incident_edge(&m_edges[incident_edge_idx]);
        }
    }

    // Copy Voronoi vertices.
    m_vertices.reserve(voronoi_diagram.num_vertices());
    for (const vertex_type &vertex : voronoi_diagram.vertices()) {
        m_vertices.emplace_back(vertex.x(), vertex.y());
        m_vertices.back().color(vertex.color());

        if (vertex.incident_edge()) {
            size_t incident_edge_idx = vertex.incident_edge() - voronoi_diagram.edges().data();
            m_vertices.back().incident_edge(&m_edges[incident_edge_idx]);
        }
    }

    // Assign all pointers for each Voronoi edge.
    for (const edge_type &old_edge : voronoi_diagram.edges()) {
        size_t     edge_idx = &old_edge - voronoi_diagram.edges().data();
        edge_type &new_edge = m_edges[edge_idx];

        if (old_edge.cell()) {
            size_t cell_idx = old_edge.cell() - voronoi_diagram.cells().data();
            new_edge.cell(&m_cells[cell_idx]);
        }

        if (old_edge.vertex0()) {
            size_t vertex0_idx = old_edge.vertex0() - voronoi_diagram.vertices().data();
            new_edge.vertex0(&m_vertices[vertex0_idx]);
        }

        if (old_edge.twin()) {
            size_t twin_edge_idx = old_edge.twin() - voronoi_diagram.edges().data();
            new_edge.twin(&m_edges[twin_edge_idx]);
        }

        if (old_edge.next()) {
            size_t next_edge_idx = old_edge.next() - voronoi_diagram.edges().data();
            new_edge.next(&m_edges[next_edge_idx]);
        }

        if (old_edge.prev()) {
            size_t prev_edge_idx = old_edge.prev() - voronoi_diagram.edges().data();
            new_edge.prev(&m_edges[prev_edge_idx]);
        }
    }

    m_voronoi_diagram.clear();
    m_is_modified = true;
}

template<typename SegmentIterator>
typename boost::polygon::enable_if<
    typename boost::polygon::gtl_if<typename boost::polygon::is_segment_concept<
        typename boost::polygon::geometry_concept<typename std::iterator_traits<SegmentIterator>::value_type>::type>::type>::type,
    VoronoiDiagram::IssueType>::type
VoronoiDiagram::detect_known_issues(const VoronoiDiagram &voronoi_diagram, SegmentIterator segment_begin, SegmentIterator segment_end)
{
    if (const IssueType edge_issue_type = detect_known_voronoi_edge_issues(voronoi_diagram); edge_issue_type != IssueType::NO_ISSUE_DETECTED) {
        return edge_issue_type;
    } else if (const IssueType cell_issue_type = detect_known_voronoi_cell_issues(voronoi_diagram, segment_begin, segment_end); cell_issue_type != IssueType::NO_ISSUE_DETECTED) {
        return cell_issue_type;
    } else if (!VoronoiUtilsCgal::is_voronoi_diagram_planar_angle(voronoi_diagram, segment_begin, segment_end)) {
        // Detection of non-planar Voronoi diagram detects at least GH issues #8474, #8514 and #8446.
        return IssueType::NON_PLANAR_VORONOI_DIAGRAM;
    }

    return IssueType::NO_ISSUE_DETECTED;
}

template<typename SegmentIterator>
typename boost::polygon::enable_if<
    typename boost::polygon::gtl_if<typename boost::polygon::is_segment_concept<
        typename boost::polygon::geometry_concept<typename std::iterator_traits<SegmentIterator>::value_type>::type>::type>::type,
    VoronoiDiagram::IssueType>::type
VoronoiDiagram::detect_known_voronoi_cell_issues(const VoronoiDiagram &voronoi_diagram,
                                                 const SegmentIterator segment_begin,
                                                 const SegmentIterator segment_end)
{
    using Segment          = typename std::iterator_traits<SegmentIterator>::value_type;
    using Point            = typename boost::polygon::segment_point_type<Segment>::type;
    using SegmentCellRange = SegmentCellRange<Point>;

    for (VD::cell_type cell : voronoi_diagram.cells()) {
        if (cell.is_degenerate() || !cell.contains_segment())
            continue; // Skip degenerated cell that has no spoon. Also, skip a cell that doesn't contain a segment.

        if (const SegmentCellRange cell_range = VoronoiUtils::compute_segment_cell_range(cell, segment_begin, segment_end); cell_range.is_valid()) {
            // Detection if Voronoi edge is intersecting input segment.
            // It detects this type of issue at least in GH issues #8446, #8474 and #8514.

            const Segment &source_segment      = Geometry::VoronoiUtils::get_source_segment(cell, segment_begin, segment_end);
            const Vec2d    source_segment_from = boost::polygon::segment_traits<Segment>::get(source_segment, boost::polygon::LOW).template cast<double>();
            const Vec2d    source_segment_to   = boost::polygon::segment_traits<Segment>::get(source_segment, boost::polygon::HIGH).template cast<double>();
            const Vec2d    source_segment_vec  = source_segment_to - source_segment_from;

            // All Voronoi vertices must be on the left side of the source segment, otherwise the Voronoi diagram is invalid.
            for (const VD::edge_type *edge = cell_range.edge_begin; edge != cell_range.edge_end; edge = edge->next()) {
                if (edge->is_infinite()) {
                    // When there is a missing Voronoi vertex, we may encounter an infinite Voronoi edge.
                    // This happens, for example, in GH issue #8846.
                    return IssueType::MISSING_VORONOI_VERTEX;
                } else if (const Vec2d edge_v1(edge->vertex1()->x(), edge->vertex1()->y()); Slic3r::cross2(source_segment_vec, edge_v1 - source_segment_from) < 0) {
                    return IssueType::VORONOI_EDGE_INTERSECTING_INPUT_SEGMENT;
                }
            }
        } else {
            // When there is a missing Voronoi vertex (especially at one of the endpoints of the input segment),
            // the returned cell_range is marked as invalid.
            // It detects this type of issue at least in GH issue #8846.
            return IssueType::MISSING_VORONOI_VERTEX;
        }
    }

    return IssueType::NO_ISSUE_DETECTED;
}

VoronoiDiagram::IssueType VoronoiDiagram::detect_known_voronoi_edge_issues(const VoronoiDiagram &voronoi_diagram)
{
    for (const voronoi_diagram_type::edge_type &edge : voronoi_diagram.edges()) {
        if (edge.is_finite()) {
            assert(edge.vertex0() != nullptr && edge.vertex1() != nullptr);
            if (edge.vertex0() == nullptr || edge.vertex1() == nullptr || !VoronoiUtils::is_finite(*edge.vertex0()) || !VoronoiUtils::is_finite(*edge.vertex1()))
                return IssueType::FINITE_EDGE_WITH_NON_FINITE_VERTEX;

            if (edge.is_curved() && !edge.cell()->contains_point() && !edge.twin()->cell()->contains_point())
                return IssueType::PARABOLIC_VORONOI_EDGE_WITHOUT_FOCUS_POINT;
        }
    }

    return IssueType::NO_ISSUE_DETECTED;
}

template<typename SegmentIterator>
typename boost::polygon::enable_if<
    typename boost::polygon::gtl_if<typename boost::polygon::is_segment_concept<
        typename boost::polygon::geometry_concept<typename std::iterator_traits<SegmentIterator>::value_type>::type>::type>::type,
    VoronoiDiagram::IssueType>::type
VoronoiDiagram::try_to_repair_degenerated_voronoi_diagram(const SegmentIterator segment_begin, const SegmentIterator segment_end)
{
    IssueType issue_type = m_issue_type;

    const std::vector<double> fix_angles = {PI / 6, PI / 5, PI / 7, PI / 11};
    for (const double fix_angle : fix_angles) {
        issue_type = try_to_repair_degenerated_voronoi_diagram_by_rotation(segment_begin, segment_end, fix_angle);
        if (issue_type == IssueType::NO_ISSUE_DETECTED) {
            return issue_type;
        }
    }

    return issue_type;
}

inline VD::vertex_type::color_type encode_input_segment_endpoint(const VD::cell_type::source_index_type cell_source_index, const boost::polygon::direction_1d dir)
{
    return (cell_source_index + 1) << 1 | (dir.to_int() ? 1 : 0);
}

template<typename SegmentIterator>
inline typename boost::polygon::enable_if<
    typename boost::polygon::gtl_if<typename boost::polygon::is_segment_concept<
        typename boost::polygon::geometry_concept<typename std::iterator_traits<SegmentIterator>::value_type>::type>::type>::type,
    typename boost::polygon::segment_point_type<typename std::iterator_traits<SegmentIterator>::value_type>::type>::type
decode_input_segment_endpoint(const VD::vertex_type::color_type color, const SegmentIterator segment_begin, const SegmentIterator segment_end)
{
    using SegmentType = typename std::iterator_traits<SegmentIterator>::value_type;
    using PointType   = typename boost::polygon::segment_traits<SegmentType>::point_type;

    const size_t          segment_idx  = (color >> 1) - 1;
    const SegmentIterator segment_it   = segment_begin + segment_idx;
    const PointType       source_point = boost::polygon::segment_traits<SegmentType>::get(*segment_it, ((color & 1) ? boost::polygon::HIGH :
                                                                                                                      boost::polygon::LOW));
    return source_point;
}

template<typename SegmentIterator>
typename boost::polygon::enable_if<
    typename boost::polygon::gtl_if<typename boost::polygon::is_segment_concept<
        typename boost::polygon::geometry_concept<typename std::iterator_traits<SegmentIterator>::value_type>::type>::type>::type,
    VoronoiDiagram::IssueType>::type
VoronoiDiagram::try_to_repair_degenerated_voronoi_diagram_by_rotation(const SegmentIterator segment_begin,
                                                                      const SegmentIterator segment_end,
                                                                      const double          fix_angle)
{
    using SegmentType = typename std::iterator_traits<SegmentIterator>::value_type;
    using PointType   = typename boost::polygon::segment_traits<SegmentType>::point_type;

    // Copy all segments and rotate their vertices.
    std::vector<VoronoiDiagram::Segment> segments_rotated;
    segments_rotated.reserve(std::distance(segment_begin, segment_end));
    for (auto segment_it = segment_begin; segment_it != segment_end; ++segment_it) {
        PointType from = boost::polygon::segment_traits<SegmentType>::get(*segment_it, boost::polygon::LOW);
        PointType to   = boost::polygon::segment_traits<SegmentType>::get(*segment_it, boost::polygon::HIGH);
        segments_rotated.emplace_back(from.rotated(fix_angle), to.rotated(fix_angle));
    }

    BoundedVoronoiDiagram voronoi_diagram_rotated;
    try {
        boost::polygon::construct_voronoi(segments_rotated.begin(), segments_rotated.end(), &voronoi_diagram_rotated);
    } catch (const InvalidVoronoiTopology &error) {
        BOOST_LOG_TRIVIAL(warning) << error.what() << "; rotation=" << fix_angle
                                   << ", segments=" << segments_rotated.size();
        return IssueType::UNKNOWN;
    }

    // Work on a complete candidate until all coordinates have been restored.
    // Rejected attempts must not overwrite the previous complete diagram.
    VoronoiDiagram candidate;
    candidate.copy_to_local(voronoi_diagram_rotated);
    const IssueType issue_type = detect_known_issues(candidate, segments_rotated.begin(), segments_rotated.end());
    // We want to remap all Voronoi vertices at the endpoints of input segments
    // to ensure that Voronoi vertices at endpoints will be preserved after rotation.
    // So we assign every Voronoi vertices color to map this Vertex into input segments.
    for (cell_type cell : candidate.m_cells) {
        if (cell.is_degenerate())
            continue;

        if (cell.contains_segment()) {
            if (const SegmentCellRange cell_range = VoronoiUtils::compute_segment_cell_range(cell, segments_rotated.begin(), segments_rotated.end()); cell_range.is_valid()) {
                if (cell_range.edge_end->vertex1()->color() == 0) {
                    // Vertex 1 of edge_end points to the starting endpoint of the input segment (from() or line.a).
                    VD::vertex_type::color_type color = encode_input_segment_endpoint(cell.source_index(), boost::polygon::LOW);
                    cell_range.edge_end->vertex1()->color(color);
                }

                if (cell_range.edge_begin->vertex0()->color() == 0) {
                    // Vertex 0 of edge_end points to the ending endpoint of the input segment (to() or line.b).
                    VD::vertex_type::color_type color = encode_input_segment_endpoint(cell.source_index(), boost::polygon::HIGH);
                    cell_range.edge_begin->vertex0()->color(color);
                }
            }
            // A missing endpoint was already reported by detect_known_issues.
            // Preserve other endpoint mappings and try the next repair angle.
        }

        // FIXME @hejllukas: Implement mapping also for source points and not just for source segments.
    }

    // Rotate all Voronoi vertices back.
    // When a Voronoi vertex can be mapped to the input segment endpoint, then we don't need to do rotation back.
    for (vertex_type &vertex : candidate.m_vertices) {
        if (vertex.color() == 0) {
            // This vertex isn't mapped to any vertex, so we rotate it back.
            vertex = VoronoiUtils::make_rotated_vertex(vertex, -fix_angle);
        } else {
            // This vertex can be mapped to the input segment endpoint.
            PointType   endpoint = decode_input_segment_endpoint(vertex.color(), segment_begin, segment_end);
            vertex_type endpoint_vertex{double(endpoint.x()), double(endpoint.y())};
            endpoint_vertex.incident_edge(vertex.incident_edge());
            endpoint_vertex.color(vertex.color());
            vertex = endpoint_vertex;
        }
    }

    // We have to clear all marked vertices because some algorithms expect that all vertices have a color equal to 0.
    for (vertex_type &vertex : candidate.m_vertices)
        vertex.color(0);

    m_vertices.swap(candidate.m_vertices);
    m_edges.swap(candidate.m_edges);
    m_cells.swap(candidate.m_cells);
    m_voronoi_diagram.clear();
    m_is_modified = true;
    return issue_type;
}

} // namespace Slic3r::Geometry
