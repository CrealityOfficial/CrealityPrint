#include "PaintBVH.hpp"

#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>
#include <numeric>

namespace Slic3r {

namespace {

constexpr uint32_t k_invalid_chunk_id = std::numeric_limits<uint32_t>::max();

BoundingBoxf3 build_mesh_bbox(const TriangleMesh& mesh)
{
    BoundingBoxf3 bbox;
    for (const Vec3f& vertex : mesh.its.vertices)
        bbox.merge(vertex.cast<double>());
    return bbox;
}

int longest_axis(const BoundingBoxf3& bbox)
{
    const Vec3d size = bbox.size();
    if (size(0) >= size(1) && size(0) >= size(2))
        return 0;
    if (size(1) >= size(2))
        return 1;
    return 2;
}

Vec3d facet_center(const indexed_triangle_set& its, int facet_idx)
{
    const stl_triangle_vertex_indices& face = its.indices[static_cast<size_t>(facet_idx)];
    return (its.vertices[static_cast<size_t>(face(0))] +
            its.vertices[static_cast<size_t>(face(1))] +
            its.vertices[static_cast<size_t>(face(2))]).cast<double>() / 3.0;
}

BoundingBoxf3 make_query_bbox(const Vec3d& p0, const Vec3d& p1, double radius)
{
    BoundingBoxf3 bbox;
    bbox.merge(p0);
    bbox.merge(p1);
    if (radius > 0.0)
        bbox.offset(radius);
    return bbox;
}

bool bbox_overlaps(const BoundingBoxf3& lhs, const BoundingBoxf3& rhs)
{
    if (!lhs.defined || !rhs.defined)
        return false;

    return lhs.min(0) <= rhs.max(0) && lhs.max(0) >= rhs.min(0) &&
           lhs.min(1) <= rhs.max(1) && lhs.max(1) >= rhs.min(1) &&
           lhs.min(2) <= rhs.max(2) && lhs.max(2) >= rhs.min(2);
}

bool bbox_intersects_sphere(const BoundingBoxf3& bbox, const Vec3d& center, double radius)
{
    if (!bbox.defined)
        return false;

    const double radius_sq = radius * radius;
    double       distance_sq = 0.0;

    for (int axis = 0; axis < 3; ++axis) {
        if (center(axis) < bbox.min(axis)) {
            const double delta = bbox.min(axis) - center(axis);
            distance_sq += delta * delta;
        } else if (center(axis) > bbox.max(axis)) {
            const double delta = center(axis) - bbox.max(axis);
            distance_sq += delta * delta;
        }
    }

    return distance_sq <= radius_sq;
}

bool segment_intersects_bbox(const Vec3d& p0, const Vec3d& p1, const BoundingBoxf3& bbox)
{
    if (!bbox.defined)
        return false;

    const Vec3d direction = p1 - p0;
    double      t_min = 0.0;
    double      t_max = 1.0;

    for (int axis = 0; axis < 3; ++axis) {
        const double dir_axis = direction(axis);
        if (std::abs(dir_axis) <= std::numeric_limits<double>::epsilon()) {
            if (p0(axis) < bbox.min(axis) || p0(axis) > bbox.max(axis))
                return false;
            continue;
        }

        const double inv_dir = 1.0 / dir_axis;
        double       t0 = (bbox.min(axis) - p0(axis)) * inv_dir;
        double       t1 = (bbox.max(axis) - p0(axis)) * inv_dir;
        if (t0 > t1)
            std::swap(t0, t1);

        t_min = std::max(t_min, t0);
        t_max = std::min(t_max, t1);
        if (t_min > t_max)
            return false;
    }

    return true;
}

bool bbox_intersects_capsule(const BoundingBoxf3& bbox, const Vec3d& p0, const Vec3d& p1, double radius)
{
    if (!bbox.defined)
        return false;

    BoundingBoxf3 expanded_bbox = bbox;
    if (radius > 0.0)
        expanded_bbox.offset(radius);

    // Conservative capsule-vs-box refinement: test the brush segment against the chunk
    // box expanded by the brush radius. This is much tighter than the outer capsule bbox.
    return segment_intersects_bbox(p0, p1, expanded_bbox);
}

bool any_dirty_flags(PaintChunkDirtyFlags flags)
{
    return flags.has(PaintChunkDirtyFlag::SelectionDirty) ||
           flags.has(PaintChunkDirtyFlag::PreviewDirty) ||
           flags.has(PaintChunkDirtyFlag::GeometryDirty) ||
           flags.has(PaintChunkDirtyFlag::ContourDirty) ||
           flags.has(PaintChunkDirtyFlag::TopologyDirty);
}

bool dirty_flags_intersect(PaintChunkDirtyFlags lhs, PaintChunkDirtyFlags rhs)
{
    return (lhs.has(PaintChunkDirtyFlag::SelectionDirty) && rhs.has(PaintChunkDirtyFlag::SelectionDirty)) ||
           (lhs.has(PaintChunkDirtyFlag::PreviewDirty) && rhs.has(PaintChunkDirtyFlag::PreviewDirty)) ||
           (lhs.has(PaintChunkDirtyFlag::GeometryDirty) && rhs.has(PaintChunkDirtyFlag::GeometryDirty)) ||
           (lhs.has(PaintChunkDirtyFlag::ContourDirty) && rhs.has(PaintChunkDirtyFlag::ContourDirty)) ||
           (lhs.has(PaintChunkDirtyFlag::TopologyDirty) && rhs.has(PaintChunkDirtyFlag::TopologyDirty));
}

PaintChunkDirtyFlags subtract_dirty_flags(PaintChunkDirtyFlags source, PaintChunkDirtyFlags to_remove)
{
    PaintChunkDirtyFlags result;
    result |= only_if(source.has(PaintChunkDirtyFlag::SelectionDirty) && !to_remove.has(PaintChunkDirtyFlag::SelectionDirty), PaintChunkDirtyFlag::SelectionDirty);
    result |= only_if(source.has(PaintChunkDirtyFlag::PreviewDirty) && !to_remove.has(PaintChunkDirtyFlag::PreviewDirty), PaintChunkDirtyFlag::PreviewDirty);
    result |= only_if(source.has(PaintChunkDirtyFlag::GeometryDirty) && !to_remove.has(PaintChunkDirtyFlag::GeometryDirty), PaintChunkDirtyFlag::GeometryDirty);
    result |= only_if(source.has(PaintChunkDirtyFlag::ContourDirty) && !to_remove.has(PaintChunkDirtyFlag::ContourDirty), PaintChunkDirtyFlag::ContourDirty);
    result |= only_if(source.has(PaintChunkDirtyFlag::TopologyDirty) && !to_remove.has(PaintChunkDirtyFlag::TopologyDirty), PaintChunkDirtyFlag::TopologyDirty);
    return result;
}

} // namespace

bool PaintChunk::has_dirty_flags(PaintChunkDirtyFlags required_flags) const
{
    return any_dirty_flags(required_flags) ? dirty_flags_intersect(dirty_flags, required_flags) : any_dirty_flags(dirty_flags);
}

void PaintChunk::clear_dirty_flags()
{
    dirty_flags = PaintChunkDirtyFlags();
}

void MeshChunkTree::clear()
{
    m_mesh_idx = -1;
    m_mesh_bbox_local.reset();
    m_chunk_build_params = PaintChunkBuildParams();
    m_nodes.clear();
    m_chunks.clear();
    m_facet_to_chunk.clear();
    m_last_query_stats.reset();
}

void MeshChunkTree::build_from_mesh(const TriangleMesh& mesh, const PaintChunkBuildParams& params)
{
    m_mesh_bbox_local.reset();
    m_chunk_build_params = params;
    m_nodes.clear();
    m_chunks.clear();
    m_facet_to_chunk.clear();
    m_last_query_stats.reset(m_mesh_idx);

    m_mesh_bbox_local = build_mesh_bbox(mesh);

    const size_t facet_count = mesh.its.indices.size();
    if (facet_count == 0)
        return;

    m_facet_to_chunk.assign(facet_count, k_invalid_chunk_id);

    std::vector<int> facet_order(facet_count);
    std::iota(facet_order.begin(), facet_order.end(), 0);

    if (m_chunk_build_params.split_strategy == PaintChunkSplitStrategy::LongestAxisMedian && facet_count > 1) {
        std::vector<Vec3d> centers(facet_count);
        for (size_t facet_idx = 0; facet_idx < facet_count; ++facet_idx)
            centers[facet_idx] = facet_center(mesh.its, static_cast<int>(facet_idx));

        // One global axis produces thin slabs spanning the other two axes.
        // Partition recursively in 3D before forming the fixed-size chunks.
        const size_t target = std::max<uint32_t>(1u, params.target_facets_per_chunk);
        const auto partition = [&](const auto& self, size_t begin, size_t end) -> void {
            if (end - begin <= target) return;
            BoundingBoxf3 bounds;
            for (size_t i = begin; i < end; ++i)
                bounds.merge(centers[static_cast<size_t>(facet_order[i])]);
            const int axis = longest_axis(bounds);
            // Split at complete chunk boundaries so the leaf loop does not
            // merge facets from unrelated spatial partitions.
            const size_t chunk_count = (end - begin + target - 1u) / target;
            const size_t middle = begin + (chunk_count / 2u) * target;
            std::nth_element(facet_order.begin() + begin, facet_order.begin() + middle,
                facet_order.begin() + end, [&centers, axis](int lhs, int rhs) {
                    const double a = centers[static_cast<size_t>(lhs)](axis);
                    const double b = centers[static_cast<size_t>(rhs)](axis);
                    return a < b || (a == b && lhs < rhs);
                });
            self(self, begin, middle);
            self(self, middle, end);
        };
        partition(partition, 0u, facet_count);
    }

    const uint32_t target_facets = std::max<uint32_t>(1u, m_chunk_build_params.target_facets_per_chunk);
    m_chunks.reserve((facet_count + target_facets - 1) / target_facets);

    for (size_t begin = 0; begin < facet_count; begin += target_facets) {
        const size_t end = std::min(facet_count, begin + target_facets);

        PaintChunk chunk;
        chunk.chunk_id = static_cast<uint32_t>(m_chunks.size());
        chunk.facet_indices.reserve(end - begin);
        if (m_chunk_build_params.build_vertex_indices)
            chunk.vertex_indices.reserve((end - begin) * 3);

        for (size_t order_idx = begin; order_idx < end; ++order_idx) {
            const int facet_idx = facet_order[order_idx];
            const stl_triangle_vertex_indices& face = mesh.its.indices[static_cast<size_t>(facet_idx)];

            chunk.facet_indices.emplace_back(facet_idx);
            m_facet_to_chunk[static_cast<size_t>(facet_idx)] = chunk.chunk_id;

            for (int corner = 0; corner < 3; ++corner) {
                const int vertex_idx = face(corner);
                if (m_chunk_build_params.build_vertex_indices)
                    chunk.vertex_indices.emplace_back(vertex_idx);
                chunk.bbox_local.merge(mesh.its.vertices[static_cast<size_t>(vertex_idx)].cast<double>());
            }
        }

        std::sort(chunk.facet_indices.begin(), chunk.facet_indices.end());
        if (m_chunk_build_params.build_vertex_indices)
            sort_remove_duplicates(chunk.vertex_indices);
        chunk.triangle_count_estimate = static_cast<uint32_t>(chunk.facet_indices.size());
        m_chunks.emplace_back(std::move(chunk));
    }

    if (m_chunk_build_params.build_neighbor_chunks) {
        const std::vector<Vec3i32> face_neighbors = its_face_neighbors(mesh.its);
        for (size_t facet_idx = 0; facet_idx < face_neighbors.size(); ++facet_idx) {
            const int chunk_id = chunk_for_facet(static_cast<int>(facet_idx));
            if (chunk_id < 0)
                continue;

            const Vec3i32& neighbors = face_neighbors[facet_idx];
            for (int edge = 0; edge < 3; ++edge) {
                const int neighbor_facet_idx = neighbors(edge);
                if (neighbor_facet_idx < 0)
                    continue;

                const int neighbor_chunk_id = chunk_for_facet(neighbor_facet_idx);
                if (neighbor_chunk_id >= 0 && neighbor_chunk_id != chunk_id)
                    m_chunks[static_cast<size_t>(chunk_id)].neighbor_chunks.emplace_back(neighbor_chunk_id);
            }
        }

        for (PaintChunk& chunk : m_chunks)
            sort_remove_duplicates(chunk.neighbor_chunks);
    }

    m_nodes.reserve(std::max<size_t>(1, m_chunks.size() * 2));
    build_node_hierarchy(0, static_cast<uint32_t>(m_chunks.size()), 0);
    size_t facet_capacity_bytes = 0;
    size_t vertex_capacity_bytes = 0;
    size_t neighbor_capacity_bytes = 0;
    for (const PaintChunk& chunk : m_chunks) {
        facet_capacity_bytes += chunk.facet_indices.capacity() * sizeof(int);
        vertex_capacity_bytes += chunk.vertex_indices.capacity() * sizeof(int);
        neighbor_capacity_bytes += chunk.neighbor_chunks.capacity() * sizeof(int);
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=paint_bvh_build result=complete"
            << " mesh_idx=" << m_mesh_idx
            << " source_facets=" << facet_count
            << " chunk_count=" << m_chunks.size()
            << " build_vertex_indices=" << PaintProfiling::bool_flag(m_chunk_build_params.build_vertex_indices)
            << " build_neighbor_chunks=" << PaintProfiling::bool_flag(m_chunk_build_params.build_neighbor_chunks)
            << " facet_to_chunk_capacity_bytes=" << m_facet_to_chunk.capacity() * sizeof(uint32_t)
            << " chunk_facet_capacity_bytes=" << facet_capacity_bytes
            << " chunk_vertex_capacity_bytes=" << vertex_capacity_bytes
            << " chunk_neighbor_capacity_bytes=" << neighbor_capacity_bytes
            << " node_capacity_bytes=" << m_nodes.capacity() * sizeof(PaintBVHNode)
            << " chunk_capacity_bytes=" << m_chunks.capacity() * sizeof(PaintChunk);
    });
}

int MeshChunkTree::chunk_for_facet(int facet_idx) const
{
    if (facet_idx < 0 || static_cast<size_t>(facet_idx) >= m_facet_to_chunk.size())
        return -1;

    const uint32_t chunk_id = m_facet_to_chunk[static_cast<size_t>(facet_idx)];
    return chunk_id == k_invalid_chunk_id ? -1 : static_cast<int>(chunk_id);
}

const PaintChunk* MeshChunkTree::chunk_ptr(int chunk_id) const
{
    return (chunk_id >= 0 && static_cast<size_t>(chunk_id) < m_chunks.size()) ? &m_chunks[static_cast<size_t>(chunk_id)] : nullptr;
}

PaintChunk* MeshChunkTree::chunk_ptr(int chunk_id)
{
    return (chunk_id >= 0 && static_cast<size_t>(chunk_id) < m_chunks.size()) ? &m_chunks[static_cast<size_t>(chunk_id)] : nullptr;
}

const PaintChunk& MeshChunkTree::chunk(int chunk_id) const
{
    assert(chunk_id >= 0 && static_cast<size_t>(chunk_id) < m_chunks.size());
    return m_chunks[static_cast<size_t>(chunk_id)];
}

PaintChunk& MeshChunkTree::chunk(int chunk_id)
{
    assert(chunk_id >= 0 && static_cast<size_t>(chunk_id) < m_chunks.size());
    return m_chunks[static_cast<size_t>(chunk_id)];
}

void MeshChunkTree::query_bbox(const BoundingBoxf3& bbox, std::vector<int>& out_chunks) const
{
    PaintBVHQueryStats stats;
    stats.reset(m_mesh_idx);
    out_chunks.clear();
    query_bbox_impl(bbox, out_chunks, stats);
    refresh_query_stats(stats);
}

void MeshChunkTree::query_sphere(const Vec3f& center, float radius, std::vector<int>& out_chunks) const
{
    PaintBVHQueryStats stats;
    stats.reset(m_mesh_idx);
    out_chunks.clear();

    const Vec3d sphere_center = center.cast<double>();
    const double sphere_radius = std::max(0.0, static_cast<double>(radius));
    const BoundingBoxf3 query_bbox = make_query_bbox(sphere_center, sphere_center, sphere_radius);

    std::vector<int> candidate_chunks;
    query_bbox_impl(query_bbox, candidate_chunks, stats);
    stats.candidate_chunks = candidate_chunks.size();

    for (int chunk_id : candidate_chunks) {
        ++stats.chunk_bbox_tests;
        const PaintChunk* paint_chunk = chunk_ptr(chunk_id);
        if (paint_chunk != nullptr && bbox_intersects_sphere(paint_chunk->bbox_local, sphere_center, sphere_radius))
            out_chunks.emplace_back(chunk_id);
    }

    stats.emitted_chunks = out_chunks.size();
    refresh_query_stats(stats);
}

void MeshChunkTree::query_capsule(const Vec3f& p0, const Vec3f& p1, float radius, std::vector<int>& out_chunks) const
{
    PaintBVHQueryStats stats;
    stats.reset(m_mesh_idx);
    out_chunks.clear();

    const Vec3d capsule_p0 = p0.cast<double>();
    const Vec3d capsule_p1 = p1.cast<double>();
    const double capsule_radius = std::max(0.0, static_cast<double>(radius));
    const BoundingBoxf3 query_bbox = make_query_bbox(capsule_p0, capsule_p1, capsule_radius);

    std::vector<int> candidate_chunks;
    query_bbox_impl(query_bbox, candidate_chunks, stats);
    stats.candidate_chunks = candidate_chunks.size();

    for (int chunk_id : candidate_chunks) {
        ++stats.chunk_bbox_tests;
        const PaintChunk* paint_chunk = chunk_ptr(chunk_id);
        if (paint_chunk != nullptr && bbox_intersects_capsule(paint_chunk->bbox_local, capsule_p0, capsule_p1, capsule_radius))
            out_chunks.emplace_back(chunk_id);
    }

    stats.emitted_chunks = out_chunks.size();
    refresh_query_stats(stats);
}

void MeshChunkTree::mark_chunk_dirty(int chunk_id, PaintChunkDirtyFlags flags, uint64_t epoch)
{
    PaintChunk* paint_chunk = chunk_ptr(chunk_id);
    if (paint_chunk == nullptr)
        return;

    paint_chunk->dirty_flags |= flags;
    paint_chunk->last_update_epoch = epoch;
}

void MeshChunkTree::mark_chunks_dirty(const std::vector<int>& chunk_ids, PaintChunkDirtyFlags flags, uint64_t epoch)
{
    for (int chunk_id : chunk_ids)
        mark_chunk_dirty(chunk_id, flags, epoch);
}

void MeshChunkTree::consume_dirty_chunks(std::vector<int>& out_chunks, PaintChunkDirtyFlags required_flags)
{
    out_chunks.clear();
    for (PaintChunk& paint_chunk : m_chunks) {
        if (!paint_chunk.has_dirty_flags(required_flags))
            continue;

        out_chunks.emplace_back(static_cast<int>(paint_chunk.chunk_id));
        paint_chunk.dirty_flags = any_dirty_flags(required_flags) ? subtract_dirty_flags(paint_chunk.dirty_flags, required_flags) : PaintChunkDirtyFlags();
    }
}

int MeshChunkTree::build_node_hierarchy(uint32_t chunk_begin, uint32_t chunk_end, uint16_t depth)
{
    assert(chunk_begin < chunk_end);

    const int node_idx = static_cast<int>(m_nodes.size());
    m_nodes.emplace_back();

    PaintBVHNode node;
    node.chunk_begin = chunk_begin;
    node.chunk_count = chunk_end - chunk_begin;
    node.depth = depth;
    for (uint32_t chunk_idx = chunk_begin; chunk_idx < chunk_end; ++chunk_idx)
        node.bbox_local.merge(m_chunks[chunk_idx].bbox_local);

    m_nodes[static_cast<size_t>(node_idx)] = node;

    if (node.chunk_count <= 1 || depth >= m_chunk_build_params.max_tree_depth)
        return node_idx;

    const uint32_t split = chunk_begin + node.chunk_count / 2;
    m_nodes[static_cast<size_t>(node_idx)].left_child = build_node_hierarchy(chunk_begin, split, static_cast<uint16_t>(depth + 1));
    m_nodes[static_cast<size_t>(node_idx)].right_child = build_node_hierarchy(split, chunk_end, static_cast<uint16_t>(depth + 1));
    return node_idx;
}

void MeshChunkTree::query_bbox_impl(const BoundingBoxf3& bbox, std::vector<int>& out_chunks, PaintBVHQueryStats& stats) const
{
    if (m_nodes.empty() || !bbox.defined)
        return;

    query_bbox_recursive(0, bbox, out_chunks, stats);
    stats.candidate_chunks = out_chunks.size();
    stats.emitted_chunks = out_chunks.size();
}

void MeshChunkTree::query_bbox_recursive(int node_idx, const BoundingBoxf3& bbox, std::vector<int>& out_chunks, PaintBVHQueryStats& stats) const
{
    if (node_idx < 0)
        return;

    const PaintBVHNode& node = m_nodes[static_cast<size_t>(node_idx)];
    ++stats.node_bbox_tests;
    if (!bbox_overlaps(node.bbox_local, bbox))
        return;

    ++stats.node_hits;
    if (node.is_leaf()) {
        for (uint32_t offset = 0; offset < node.chunk_count; ++offset)
            out_chunks.emplace_back(static_cast<int>(m_chunks[static_cast<size_t>(node.chunk_begin + offset)].chunk_id));
        return;
    }

    query_bbox_recursive(node.left_child, bbox, out_chunks, stats);
    query_bbox_recursive(node.right_child, bbox, out_chunks, stats);
}

void MeshChunkTree::refresh_query_stats(const PaintBVHQueryStats& stats) const
{
    m_last_query_stats = stats;
}

void PaintBVH::clear()
{
    m_build_params = PaintChunkBuildParams();
    m_mesh_trees.clear();
    m_mesh_revisions.clear();
    m_global_epoch = 0;
    m_last_query_stats.reset();
}

void PaintBVH::rebuild(const std::vector<const TriangleMesh*>& meshes, const PaintChunkBuildParams& params)
{
    m_build_params = params;
    m_mesh_trees.clear();
    m_mesh_trees.resize(meshes.size());
    m_mesh_revisions.assign(meshes.size(), ++m_global_epoch);
    reset_last_query_stats();

    for (size_t mesh_idx = 0; mesh_idx < meshes.size(); ++mesh_idx) {
        MeshChunkTree& mesh_tree = m_mesh_trees[mesh_idx];
        mesh_tree.clear();
        mesh_tree.set_mesh_index(static_cast<int>(mesh_idx));
        if (meshes[mesh_idx] != nullptr)
            mesh_tree.build_from_mesh(*meshes[mesh_idx], params);
    }
}

uint64_t PaintBVH::next_epoch()
{
    return ++m_global_epoch;
}

uint64_t PaintBVH::mesh_revision(int mesh_idx) const
{
    return (mesh_idx >= 0 && static_cast<size_t>(mesh_idx) < m_mesh_revisions.size()) ? m_mesh_revisions[static_cast<size_t>(mesh_idx)] : 0;
}

const MeshChunkTree* PaintBVH::tree(int mesh_idx) const
{
    return (mesh_idx >= 0 && static_cast<size_t>(mesh_idx) < m_mesh_trees.size()) ? &m_mesh_trees[static_cast<size_t>(mesh_idx)] : nullptr;
}

MeshChunkTree* PaintBVH::tree(int mesh_idx)
{
    return (mesh_idx >= 0 && static_cast<size_t>(mesh_idx) < m_mesh_trees.size()) ? &m_mesh_trees[static_cast<size_t>(mesh_idx)] : nullptr;
}

int PaintBVH::chunk_for_facet(int mesh_idx, int facet_idx) const
{
    const MeshChunkTree* mesh_tree = tree(mesh_idx);
    return mesh_tree != nullptr ? mesh_tree->chunk_for_facet(facet_idx) : -1;
}

void PaintBVH::query_bbox(int mesh_idx, const BoundingBoxf3& bbox, std::vector<int>& out_chunks) const
{
    const MeshChunkTree* mesh_tree = tree(mesh_idx);
    if (mesh_tree == nullptr) {
        out_chunks.clear();
        reset_last_query_stats(mesh_idx);
        return;
    }

    mesh_tree->query_bbox(bbox, out_chunks);
    refresh_last_query_stats(mesh_idx, mesh_tree);
}

void PaintBVH::query_sphere(int mesh_idx, const Vec3f& center, float radius, std::vector<int>& out_chunks) const
{
    const MeshChunkTree* mesh_tree = tree(mesh_idx);
    if (mesh_tree == nullptr) {
        out_chunks.clear();
        reset_last_query_stats(mesh_idx);
        return;
    }

    mesh_tree->query_sphere(center, radius, out_chunks);
    refresh_last_query_stats(mesh_idx, mesh_tree);
}

void PaintBVH::query_capsule(int mesh_idx, const Vec3f& p0, const Vec3f& p1, float radius, std::vector<int>& out_chunks) const
{
    const MeshChunkTree* mesh_tree = tree(mesh_idx);
    if (mesh_tree == nullptr) {
        out_chunks.clear();
        reset_last_query_stats(mesh_idx);
        return;
    }

    mesh_tree->query_capsule(p0, p1, radius, out_chunks);
    refresh_last_query_stats(mesh_idx, mesh_tree);
}

void PaintBVH::mark_chunk_dirty(int mesh_idx, int chunk_id, PaintChunkDirtyFlags flags)
{
    MeshChunkTree* mesh_tree = tree(mesh_idx);
    if (mesh_tree == nullptr)
        return;

    mesh_tree->mark_chunk_dirty(chunk_id, flags, next_epoch());
}

void PaintBVH::mark_chunks_dirty(int mesh_idx, const std::vector<int>& chunk_ids, PaintChunkDirtyFlags flags)
{
    MeshChunkTree* mesh_tree = tree(mesh_idx);
    if (mesh_tree == nullptr)
        return;

    mesh_tree->mark_chunks_dirty(chunk_ids, flags, next_epoch());
}

void PaintBVH::consume_dirty_chunks(int mesh_idx, std::vector<int>& out_chunks, PaintChunkDirtyFlags required_flags)
{
    MeshChunkTree* mesh_tree = tree(mesh_idx);
    if (mesh_tree == nullptr) {
        out_chunks.clear();
        return;
    }

    mesh_tree->consume_dirty_chunks(out_chunks, required_flags);
}

void PaintBVH::refresh_last_query_stats(int mesh_idx, const MeshChunkTree* mesh_tree) const
{
    if (mesh_tree == nullptr) {
        reset_last_query_stats(mesh_idx);
        return;
    }

    m_last_query_stats = mesh_tree->last_query_stats();
}

void PaintBVH::reset_last_query_stats(int mesh_idx) const
{
    m_last_query_stats.reset(mesh_idx);
}

} // namespace Slic3r
