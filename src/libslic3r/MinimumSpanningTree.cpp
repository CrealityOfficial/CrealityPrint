#include "MinimumSpanningTree.hpp"

#include <iterator>
#include <algorithm>
#include "libslic3r.h"

namespace Slic3r
{

namespace {

bool point_less(const Point& lhs, const Point& rhs)
{
    return lhs.x() < rhs.x() ||
           (lhs.x() == rhs.x() && lhs.y() < rhs.y());
}

} // namespace

#define unscale_(val) ((val) * SCALING_FACTOR)

inline double dot_with_unscale(const Point a, const Point b)
{
    return unscale_(a(0)) * unscale_(b(0)) + unscale_(a(1)) * unscale_(b(1));
}

inline double vsize2_with_unscale(const Point pt)
{
    return dot_with_unscale(pt, pt);
}

MinimumSpanningTree::MinimumSpanningTree(std::vector<Point> vertices) : adjacency_graph(prim(vertices))
{
    //Just copy over the fields.
}

auto MinimumSpanningTree::prim(std::vector<Point> vertices) const -> AdjacencyGraph_t
{
    AdjacencyGraph_t result;
    if (vertices.empty())
    {
        return result; //No vertices, so we can't create edges either.
    }
    // If there's only one vertex, we can't go creating any edges so just add the point to the adjacency list with no
    // edges
    if (vertices.size() == 1)
    {
        // unordered_map::operator[]() will construct an empty vector in place for us when we try and access an element
        // that doesnt exist
        result[*vertices.begin()];
        return result;
    }
    result.reserve(vertices.size());
    std::vector<Point> vertices_list(vertices.begin(), vertices.end());

    // The input often comes from an unordered container. Pick a stable root so the same
    // point set cannot produce a different tree merely because its iteration order changed.
    const auto root = std::min_element(vertices_list.begin(), vertices_list.end(), point_less);
    std::iter_swap(vertices_list.begin(), root);

    // Candidate state is indexed by vertices_list, not by point-address hash tables.
    std::vector<coordf_t> smallest_distance(vertices_list.size());
    std::vector<size_t> smallest_distance_to(vertices_list.size(), 0);
    std::vector<size_t> active;
    active.reserve(vertices_list.size() - 1);
    for (size_t vertex_index = 1; vertex_index < vertices_list.size(); ++vertex_index) {
        smallest_distance[vertex_index] = vsize2_with_unscale(vertices_list[vertex_index] - vertices_list[0]);
        active.push_back(vertex_index);
    }

    while (result.size() < vertices_list.size()) {
        const auto closest = std::min_element(active.begin(), active.end(), [&](size_t a, size_t b) {
            if (smallest_distance[a] != smallest_distance[b])
                return smallest_distance[a] < smallest_distance[b];
            return point_less(vertices_list[a], vertices_list[b]);
        });
        const size_t closest_index = *closest;
        const Point* closest_point = &vertices_list[closest_index];
        const Point other_end = vertices_list[smallest_distance_to[closest_index]];
        if (result.find(*closest_point) == result.end()) {
            result[*closest_point] = std::vector<Edge>();
        }
        result[*closest_point].push_back({*closest_point, other_end});
        if (result.find(other_end) == result.end()) {
            result[other_end] = std::vector<Edge>();
        }
        result[other_end].push_back({other_end, *closest_point});
        // Selection uses the complete (distance, coordinate) ordering, so swapping
        // the last active index into this slot cannot change the next chosen edge.
        *closest = active.back();
        active.pop_back();

        for (size_t vertex_index : active) {
            const coordf_t new_distance = vsize2_with_unscale(*closest_point - vertices_list[vertex_index]);
            const coordf_t old_distance = smallest_distance[vertex_index];
            const Point* old_parent = &vertices_list[smallest_distance_to[vertex_index]];
            if (new_distance < old_distance ||
                (new_distance == old_distance && point_less(*closest_point, *old_parent))) {
                smallest_distance[vertex_index] = new_distance;
                smallest_distance_to[vertex_index] = closest_index;
            }
        }
    }
    return result;

}

std::vector<Point> MinimumSpanningTree::adjacent_nodes(Point node) const
{
    std::vector<Point> result;
    AdjacencyGraph_t::const_iterator adjacency_entry = adjacency_graph.find(node);
    if (adjacency_entry != adjacency_graph.end())
    {
        const auto& edges = adjacency_entry->second;
        std::transform(edges.begin(), edges.end(), std::back_inserter(result),
                       [&node](const Edge& e) { return (e.start == node) ? e.end : e.start; });
    }
    return result;
}

std::vector<Point> MinimumSpanningTree::leaves() const
{
    std::vector<Point> result;
    for (std::pair<Point, std::vector<Edge>> node : adjacency_graph)
    {
        if (node.second.size() <= 1) //Leaves are nodes that have only one adjacent edge, or just the one node if the tree contains one node.
        {
            result.push_back(node.first);
        }
    }
    return result;
}

std::vector<Point> MinimumSpanningTree::vertices() const
{
    std::vector<Point> result;
    using MapValue = std::pair<Point, std::vector<Edge>>;
    std::transform(adjacency_graph.begin(), adjacency_graph.end(), std::back_inserter(result),
                   [](const MapValue& node) { return node.first; });
    return result;
}

}
