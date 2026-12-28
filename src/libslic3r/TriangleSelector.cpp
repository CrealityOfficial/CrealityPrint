#include "TriangleSelector.hpp"
#include "TriangleSelectorPreparation.hpp"
#include "Model.hpp"
#include "Geometry.hpp"
#include "Utils.hpp"
#include "PaintProfiling.hpp"
#include <algorithm>
#include <cstring>
#include <queue>
#include <stdexcept>
#include <type_traits>
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <boost/container/small_vector.hpp>
#include <boost/log/trivial.hpp>

#ifndef NDEBUG
//    #define EXPENSIVE_DEBUG_CHECKS
#endif // NDEBUG

namespace Slic3r {

// Check if the line is whole inside the sphere, or it is partially inside (intersecting) the sphere.
// Inspired by Christer Ericson's Real-Time Collision Detection, pp. 177-179.
static bool test_line_inside_sphere(const Vec3f &line_a, const Vec3f &line_b, const Vec3f &sphere_p, const float sphere_radius)
{
    const float sphere_radius_sqr = Slic3r::sqr(sphere_radius);
    const Vec3f line_dir          = line_b - line_a;   // n
    const Vec3f origins_diff      = line_a - sphere_p; // m

    const float m_dot_m           = origins_diff.dot(origins_diff);
    // Check if any of the end-points of the line is inside the sphere.
    if (m_dot_m <= sphere_radius_sqr || (line_b - sphere_p).squaredNorm() <= sphere_radius_sqr)
        return true;

    // Check if the infinite line is going through the sphere.
    const float n_dot_n = line_dir.dot(line_dir);
    const float m_dot_n = origins_diff.dot(line_dir);

    const float eq_a    = n_dot_n;
    const float eq_b    = m_dot_n;
    const float eq_c    = m_dot_m - sphere_radius_sqr;

    const float discr = eq_b * eq_b - eq_a * eq_c;
    // A negative discriminant corresponds to the infinite line infinite not going through the sphere.
    if (discr < 0.f)
        return false;

    // Check if the finite line is going through the sphere.
    const float discr_sqrt = std::sqrt(discr);
    const float t1         = (-eq_b - discr_sqrt) / eq_a;
    if (0.f <= t1 && t1 <= 1.f)
        return true;

    const float t2 = (-eq_b + discr_sqrt) / eq_a;
    if (0.f <= t2 && t2 <= 1.f && discr_sqrt > 0.f)
        return true;

    return false;
}

// Check if the line is whole inside the finite cylinder, or it is partially inside (intersecting) the finite cylinder.
// Inspired by Christer Ericson's Real-Time Collision Detection, pp. 194-198.
static bool test_line_inside_cylinder(const Vec3f &line_a, const Vec3f &line_b, const Vec3f &cylinder_P, const Vec3f &cylinder_Q, const float cylinder_radius)
{
    assert(cylinder_P != cylinder_Q);
    const Vec3f cylinder_dir                    = cylinder_Q - cylinder_P; // d
    auto        is_point_inside_finite_cylinder = [&cylinder_P, &cylinder_Q, &cylinder_radius, &cylinder_dir](const Vec3f &pt) {
        const Vec3f first_center_diff  = cylinder_P - pt;
        const Vec3f second_center_diff = cylinder_Q - pt;
        // First, check if the point pt is laying between planes defined by cylinder_p and cylinder_q.
        // Then check if it is inside the cylinder between cylinder_p and cylinder_q.
        return first_center_diff.dot(cylinder_dir) <= 0 && second_center_diff.dot(cylinder_dir) >= 0 &&
               (first_center_diff.cross(cylinder_dir).norm() / cylinder_dir.norm()) <= cylinder_radius;
    };

    // Check if any of the end-points of the line is inside the cylinder.
    if (is_point_inside_finite_cylinder(line_a) || is_point_inside_finite_cylinder(line_b))
       return true;

    // Check if the line is going through the cylinder.
    const Vec3f origins_diff = line_a - cylinder_P;     // m
    const Vec3f line_dir     = line_b - line_a;         // n

    const float m_dot_d = origins_diff.dot(cylinder_dir);
    const float n_dot_d = line_dir.dot(cylinder_dir);
    const float d_dot_d = cylinder_dir.dot(cylinder_dir);

    const float n_dot_n = line_dir.dot(line_dir);
    const float m_dot_n = origins_diff.dot(line_dir);
    const float m_dot_m = origins_diff.dot(origins_diff);

    const float eq_a    = d_dot_d * n_dot_n - n_dot_d * n_dot_d;
    const float eq_b    = d_dot_d * m_dot_n - n_dot_d * m_dot_d;
    const float eq_c    = d_dot_d * (m_dot_m - Slic3r::sqr(cylinder_radius)) - m_dot_d * m_dot_d;

    const float discr   = eq_b * eq_b - eq_a * eq_c;
    // A negative discriminant corresponds to the infinite line not going through the infinite cylinder.
    if (discr < 0.0f)
        return false;

    // Check if the finite line is going through the finite cylinder.
    const float discr_sqrt = std::sqrt(discr);
    const float t1         = (-eq_b - discr_sqrt) / eq_a;
    if (0.f <= t1 && t1 <= 1.f)
        if (const float cylinder_endcap_t1 = m_dot_d + t1 * n_dot_d; 0.f <= cylinder_endcap_t1 && cylinder_endcap_t1 <= d_dot_d)
            return true;

    const float t2 = (-eq_b + discr_sqrt) / eq_a;
    if (0.f <= t2 && t2 <= 1.f)
        if (const float cylinder_endcap_t2 = (m_dot_d + t2 * n_dot_d); 0.f <= cylinder_endcap_t2 && cylinder_endcap_t2 <= d_dot_d)
            return true;

    return false;
}

// Check if the line is whole inside the capsule, or it is partially inside (intersecting) the capsule.
static bool test_line_inside_capsule(const Vec3f &line_a, const Vec3f &line_b, const Vec3f &capsule_p, const Vec3f &capsule_q, const float capsule_radius) {
    assert(capsule_p != capsule_q);

    // Check if the line intersect any of the spheres forming the capsule.
    if (test_line_inside_sphere(line_a, line_b, capsule_p, capsule_radius) || test_line_inside_sphere(line_a, line_b, capsule_q, capsule_radius))
        return true;

    // Check if the line intersects the cylinder between the centers of the spheres.
    return test_line_inside_cylinder(line_a, line_b, capsule_p, capsule_q, capsule_radius);
}

#ifndef NDEBUG
bool TriangleSelector::verify_triangle_midpoints(const Triangle &tr) const
{
    for (int i = 0; i < 3; ++ i) {
        int v1   = tr.verts_idxs[i];
        int v2   = tr.verts_idxs[next_idx_modulo(i, 3)];
        int vmid = this->triangle_midpoint(tr, v1, v2);
        assert(vmid >= -1);
        if (vmid != -1) {
            Vec3f c1 = 0.5f * (m_vertices[v1].v + m_vertices[v2].v);
            Vec3f c2 = m_vertices[vmid].v;
            float d  = (c2 - c1).norm();
            assert(std::abs(d) < EPSILON);
        }
    }
    return true;
}

bool TriangleSelector::verify_triangle_neighbors(const Triangle &tr, const Vec3i32 &neighbors) const
{
    assert(neighbors(0) >= -1);
    assert(neighbors(1) >= -1);
    assert(neighbors(2) >= -1);
    assert(verify_triangle_midpoints(tr));

    for (int i = 0; i < 3; ++i)
        if (neighbors(i) != -1) {
            const Triangle &tr2 = m_triangles[neighbors(i)];
            assert(verify_triangle_midpoints(tr2));
            int v1 = tr.verts_idxs[i];
            int v2 = tr.verts_idxs[next_idx_modulo(i, 3)];
            assert(tr2.verts_idxs[0] == v1 || tr2.verts_idxs[1] == v1 || tr2.verts_idxs[2] == v1);
            int j = tr2.verts_idxs[0] == v1 ? 0 : tr2.verts_idxs[1] == v1 ? 1 : 2;
            assert(tr2.verts_idxs[j] == v1);
            assert(tr2.verts_idxs[prev_idx_modulo(j, 3)] == v2);
        }
    return true;
}
#endif // NDEBUG

// sides_to_split==-1 : just restore previous split
void TriangleSelector::Triangle::set_division(int sides_to_split, int special_side_idx)
{
    assert(sides_to_split >= 0 && sides_to_split <= 3);
    assert(special_side_idx >= 0 && special_side_idx < 3);
    assert(sides_to_split == 1 || sides_to_split == 2 || special_side_idx == 0);
    this->number_of_splits = char(sides_to_split);
    this->special_side_idx = char(special_side_idx);
}

inline bool is_point_inside_triangle(const Vec3f &pt, const Vec3f &p1, const Vec3f &p2, const Vec3f &p3)
{
    // Real-time collision detection, Ericson, Chapter 3.4
    auto barycentric = [&pt, &p1, &p2, &p3]() -> Vec3f {
        std::array<Vec3f, 3> v     = {p2 - p1, p3 - p1, pt - p1};
        float                d00   = v[0].dot(v[0]);
        float                d01   = v[0].dot(v[1]);
        float                d11   = v[1].dot(v[1]);
        float                d20   = v[2].dot(v[0]);
        float                d21   = v[2].dot(v[1]);
        float                denom = d00 * d11 - d01 * d01;

        Vec3f barycentric_cords(1.f, (d11 * d20 - d01 * d21) / denom, (d00 * d21 - d01 * d20) / denom);
        barycentric_cords.x() = barycentric_cords.x() - barycentric_cords.y() - barycentric_cords.z();
        return barycentric_cords;
    };

    Vec3f barycentric_cords = barycentric();
    return std::all_of(begin(barycentric_cords), end(barycentric_cords), [](float cord) { return 0.f <= cord && cord <= 1.0; });
}

int TriangleSelector::select_unsplit_triangle(const Vec3f &hit, int facet_idx, const Vec3i32 &neighbors) const
{
    ensure_state_materialized();
    assert(facet_idx < int(m_triangles.size()));
    const Triangle *tr = &m_triangles[facet_idx];
    if (!tr->valid())
        return -1;

    if (!tr->is_split()) {
        if (const std::array<int, 3> &t_vert = m_triangles[facet_idx].verts_idxs; is_point_inside_triangle(hit, m_vertices[t_vert[0]].v, m_vertices[t_vert[1]].v, m_vertices[t_vert[2]].v))
            return facet_idx;

        return -1;
    }

    assert(this->verify_triangle_neighbors(*tr, neighbors));

    int num_of_children = tr->number_of_split_sides() + 1;
    if (num_of_children != 1) {
        for (int i = 0; i < num_of_children; ++i) {
            assert(i < int(tr->children.size()));
            assert(tr->children[i] < int(m_triangles.size()));
            // Recursion, deep first search over the children of this triangle.
            // All children of this triangle were created by splitting a single source triangle of the original mesh.

            const std::array<int, 3> &t_vert = m_triangles[tr->children[i]].verts_idxs;
            if (is_point_inside_triangle(hit, m_vertices[t_vert[0]].v, m_vertices[t_vert[1]].v, m_vertices[t_vert[2]].v))
                return this->select_unsplit_triangle(hit, tr->children[i], this->child_neighbors(*tr, neighbors, i));
        }
    }

    return -1;
}

int TriangleSelector::select_unsplit_triangle(const Vec3f &hit, int facet_idx) const
{
    ensure_state_materialized();
    assert(facet_idx < int(m_triangles.size()));
    if (!m_triangles[facet_idx].valid())
        return -1;

    Vec3i32 neighbors = m_neighbors[facet_idx];
    assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));
    return this->select_unsplit_triangle(hit, facet_idx, neighbors);
}

int TriangleSelector::select_unsplit_triangle_at_barycentric(const Vec3f& barycentric, int facet_idx) const
{
    if (facet_idx < 0 || facet_idx >= m_orig_size_indices || !barycentric.allFinite())
        return -1;

    Vec3d source_barycentric = barycentric.cast<double>();
    source_barycentric.x() = std::max(0.0, source_barycentric.x());
    source_barycentric.y() = std::max(0.0, source_barycentric.y());
    source_barycentric.z() = std::max(0.0, source_barycentric.z());
    const double sum = source_barycentric.sum();
    if (sum <= 0.0)
        return -1;
    source_barycentric /= sum;

    const std::array<Vec3d, 3> root_source_barycentric {
        Vec3d(1.0, 0.0, 0.0),
        Vec3d(0.0, 1.0, 0.0),
        Vec3d(0.0, 0.0, 1.0)
    };
    return select_unsplit_triangle_at_barycentric_recursive(
        facet_idx, source_barycentric, root_source_barycentric);
}

int TriangleSelector::select_unsplit_triangle_at_barycentric_recursive(
    int facet_idx,
    const Vec3d& source_barycentric,
    const std::array<Vec3d, 3>& triangle_source_barycentric) const
{
    if (facet_idx < 0 || facet_idx >= int(m_triangles.size()))
        return -1;

    const Triangle& triangle = m_triangles[facet_idx];
    if (!triangle.valid())
        return -1;
    if (!triangle.is_split())
        return facet_idx;

    // Every child vertex is either a parent vertex or a midpoint of one parent
    // edge. Reconstructing those coordinates in the source-facet parameter
    // domain avoids all dependence on the condition number of world geometry.
    std::array<int, 6> vertex_ids { -1, -1, -1, -1, -1, -1 };
    std::array<Vec3d, 6> vertex_source_barycentric;
    size_t vertex_count = 3;
    for (size_t vertex_idx = 0; vertex_idx < 3; ++vertex_idx) {
        vertex_ids[vertex_idx] = triangle.verts_idxs[vertex_idx];
        vertex_source_barycentric[vertex_idx] = triangle_source_barycentric[vertex_idx];
    }

    for (int edge_idx = 0; edge_idx < 3; ++edge_idx) {
        const int next_edge_idx = next_idx_modulo(edge_idx, 3);
        const int midpoint_idx = triangle_midpoint(
            triangle, triangle.verts_idxs[edge_idx], triangle.verts_idxs[next_edge_idx]);
        if (midpoint_idx < 0)
            continue;

        bool already_added = false;
        for (size_t vertex_idx = 0; vertex_idx < vertex_count; ++vertex_idx)
            already_added |= vertex_ids[vertex_idx] == midpoint_idx;
        if (already_added)
            continue;
        if (vertex_count >= vertex_ids.size())
            return -1;

        vertex_ids[vertex_count] = midpoint_idx;
        vertex_source_barycentric[vertex_count] =
            0.5 * (triangle_source_barycentric[edge_idx] +
                   triangle_source_barycentric[next_edge_idx]);
        ++vertex_count;
    }

    auto point_inside_parameter_triangle = [&source_barycentric](const std::array<Vec3d, 3>& child) {
        constexpr double kParameterEpsilon = 1.0e-12;
        const Vec2d point(source_barycentric.y(), source_barycentric.z());
        const Vec2d a(child[0].y(), child[0].z());
        const Vec2d b(child[1].y(), child[1].z());
        const Vec2d c(child[2].y(), child[2].z());
        auto cross = [](const Vec2d& lhs, const Vec2d& rhs) {
            return lhs.x() * rhs.y() - lhs.y() * rhs.x();
        };

        const double s0 = cross(b - a, point - a);
        const double s1 = cross(c - b, point - b);
        const double s2 = cross(a - c, point - c);
        const bool has_negative = s0 < -kParameterEpsilon ||
                                  s1 < -kParameterEpsilon ||
                                  s2 < -kParameterEpsilon;
        const bool has_positive = s0 > kParameterEpsilon ||
                                  s1 > kParameterEpsilon ||
                                  s2 > kParameterEpsilon;
        return !(has_negative && has_positive);
    };

    const int child_count = triangle.number_of_split_sides() + 1;
    for (int child_idx = 0; child_idx < child_count; ++child_idx) {
        const int child_triangle_idx = triangle.children[child_idx];
        if (child_triangle_idx < 0 || child_triangle_idx >= int(m_triangles.size()))
            continue;

        const Triangle& child_triangle = m_triangles[child_triangle_idx];
        std::array<Vec3d, 3> child_source_barycentric;
        bool child_geometry_valid = true;
        for (size_t child_vertex_idx = 0; child_vertex_idx < 3; ++child_vertex_idx) {
            const int child_vertex_id = child_triangle.verts_idxs[child_vertex_idx];
            auto vertex_it = std::find(
                vertex_ids.begin(), vertex_ids.begin() + static_cast<ptrdiff_t>(vertex_count), child_vertex_id);
            if (vertex_it == vertex_ids.begin() + static_cast<ptrdiff_t>(vertex_count)) {
                child_geometry_valid = false;
                break;
            }
            const size_t source_idx = static_cast<size_t>(std::distance(vertex_ids.begin(), vertex_it));
            child_source_barycentric[child_vertex_idx] = vertex_source_barycentric[source_idx];
        }

        if (!child_geometry_valid || !point_inside_parameter_triangle(child_source_barycentric))
            continue;

        const int selected = select_unsplit_triangle_at_barycentric_recursive(
            child_triangle_idx, source_barycentric, child_source_barycentric);
        if (selected >= 0)
            return selected;
    }

    return -1;
}

void TriangleSelector::reset_last_paint_op_stats()
{
    m_paint_op_stats = {};
}

void TriangleSelector::clear_pending_changed_source_facets()
{
    ++m_pending_changed_source_facets_revision;
    m_pending_paint_changed_source_facets.clear();
    std::fill(m_pending_paint_changed_source_facet_mask.begin(), m_pending_paint_changed_source_facet_mask.end(), 0);
    m_pending_render_changed_source_facets.clear();
    std::fill(m_pending_render_changed_source_facet_mask.begin(), m_pending_render_changed_source_facet_mask.end(), 0);
}

void TriangleSelector::mark_pending_source_facet_changed(int facet_idx, std::vector<int>& pending_facets, std::vector<uint8_t>& pending_mask)
{
    if (facet_idx < 0 || facet_idx >= m_orig_size_indices)
        return;

    if (pending_mask.size() != static_cast<size_t>(m_orig_size_indices))
        pending_mask.assign(static_cast<size_t>(m_orig_size_indices), 0);

    if (pending_mask[static_cast<size_t>(facet_idx)] != 0)
        return;

    ++m_pending_changed_source_facets_revision;
    pending_mask[static_cast<size_t>(facet_idx)] = 1;
    pending_facets.emplace_back(facet_idx);
}

void TriangleSelector::mark_paint_source_facet_changed(int facet_idx)
{
    ++m_fill_region_revision;
    mark_pending_source_facet_changed(facet_idx, m_pending_paint_changed_source_facets, m_pending_paint_changed_source_facet_mask);
    mark_pending_source_facet_changed(facet_idx, m_pending_render_changed_source_facets, m_pending_render_changed_source_facet_mask);
}

void TriangleSelector::mark_render_source_facet_changed(int facet_idx)
{
    mark_pending_source_facet_changed(facet_idx, m_pending_render_changed_source_facets, m_pending_render_changed_source_facet_mask);
}

void TriangleSelector::consume_pending_source_facets(std::vector<int>& pending_facets, std::vector<uint8_t>& pending_mask, std::vector<int>& out_source_facets)
{
    ++m_pending_changed_source_facets_revision;
    out_source_facets = std::move(pending_facets);
    pending_facets.clear();
    for (int facet_idx : out_source_facets)
        if (facet_idx >= 0 && static_cast<size_t>(facet_idx) < pending_mask.size())
            pending_mask[static_cast<size_t>(facet_idx)] = 0;

    sort_remove_duplicates(out_source_facets);
}

void TriangleSelector::consume_pending_paint_changed_source_facets(std::vector<int>& out_source_facets)
{
    consume_pending_source_facets(m_pending_paint_changed_source_facets, m_pending_paint_changed_source_facet_mask, out_source_facets);
}

void TriangleSelector::consume_pending_render_changed_source_facets(std::vector<int>& out_source_facets)
{
    consume_pending_source_facets(m_pending_render_changed_source_facets, m_pending_render_changed_source_facet_mask, out_source_facets);
}
void TriangleSelector::select_patch(int facet_start, std::unique_ptr<Cursor> &&cursor, EnforcerBlockerType new_state, const Transform3d& trafo_no_translate, bool triangle_splitting, float highlight_by_angle_deg, bool red_refinement)
{
    ensure_state_materialized();
    assert(facet_start < m_orig_size_indices);

    // Save current cursor center, squared radius and camera direction, so we don't
    // have to pass it around.
    m_cursor = std::move(cursor);

    // Uniformly scaled cursors measure edges in mesh coordinates; otherwise they use world coordinates.
    const float mesh_to_world_scale = m_cursor->uniform_scaling ? m_cursor->trafo.linear().col(0).norm() : 1.f;
    const bool height_cursor = dynamic_cast<const TriangleSelector::HeightRange*>(m_cursor.get()) != nullptr;
    const float edge_limit = height_cursor ? 0.1f :
        std::min(std::sqrt(m_cursor->radius_sqr) / 5.f, 0.05f / mesh_to_world_scale);
    // The same local radius may accompany a different scale or cursor type.
    if (m_old_cursor_radius_sqr != m_cursor->radius_sqr || m_edge_limit_sqr != edge_limit * edge_limit) {
        set_edge_limit(edge_limit);
        m_old_cursor_radius_sqr = m_cursor->radius_sqr;
    }

    const float highlight_angle_limit = -cos(Geometry::deg2rad(highlight_by_angle_deg));

    // BBS
    std::vector<int> start_facets;
    HeightRange* hr_cursor = dynamic_cast<HeightRange*>(m_cursor.get());
    if (hr_cursor) {
        for (int facet_id = 0; facet_id < m_orig_size_indices; facet_id++) {
            const Triangle& tr = m_triangles[facet_id];
            if (m_cursor->is_edge_inside_cursor(tr, m_vertices)) {
                start_facets.push_back(facet_id);
            }
        }
    }
    else {
        start_facets.push_back(facet_start);
    }

    // Keep track of facets of the original mesh we already processed.
    std::vector<bool> visited(m_orig_size_indices, false);

    for (int i = 0; i < start_facets.size(); i++) {
        int start_facet_id = start_facets[i];
        if (visited[start_facet_id])
            continue;

        // Now start with the facet the pointer points to and check all adjacent facets.
        std::vector<int> facets_to_check;
        facets_to_check.reserve(16);
        facets_to_check.emplace_back(start_facet_id);

        // Breadth-first search around the hit point. facets_to_check may grow significantly large.
        // Head of the bread-first facets_to_check FIFO.
        int facet_idx = 0;
        while (facet_idx < int(facets_to_check.size())) {
            int          facet = facets_to_check[facet_idx];
            const Vec3f& facet_normal = m_face_normals[m_triangles[facet].source_triangle];
            Matrix3f     normal_matrix = static_cast<Matrix3f>(trafo_no_translate.matrix().block(0, 0, 3, 3).inverse().transpose().cast<float>());
            float        world_normal_z = (normal_matrix* facet_normal).normalized().z();
            if (!visited[facet] && (highlight_by_angle_deg == 0.f || world_normal_z < highlight_angle_limit)) {
                if (select_triangle(facet, new_state, triangle_splitting, red_refinement)) {
                    // add neighboring facets to list to be processed later
                    for (int neighbor_idx : m_neighbors[facet])
                        if (neighbor_idx >= 0 && m_cursor->is_facet_visible(neighbor_idx, m_face_normals))
                            facets_to_check.push_back(neighbor_idx);
                }
            }
            visited[facet] = true;
            ++facet_idx;
        }
    }
}

bool TriangleSelector::is_facet_clipped(int facet_idx, const ClippingPlane &clp) const
{
    for (int vert_idx : m_triangles[facet_idx].verts_idxs)
        if (clp.is_active() && clp.is_mesh_point_clipped(m_vertices[vert_idx].v))
            return true;

    return false;
}

bool TriangleSelector::fill_region_cell_keys(const FillRegionGraph& graph,
    uint64_t byte_budget, std::vector<SurfacePaintCellKey>& out) const
{
    ensure_state_materialized();
    if (graph.revision != fill_region_revision() || graph.topology_revision != fill_region_topology_revision() ||
        uint64_t(m_triangles.size()) * 4u + uint64_t(graph.facets.size()) * sizeof(SurfacePaintCellKey) > byte_budget)
        return false;
    try {
        std::vector<uint32_t> index(m_triangles.size(), UINT32_MAX);
        for (size_t i = 0; i < graph.facets.size(); ++i) {
            const int facet = graph.facets[i];
            if (facet < 0 || size_t(facet) >= index.size() || index[facet] != UINT32_MAX)
                return false;
            index[facet] = uint32_t(i);
        }
        std::vector<SurfacePaintCellKey> keys(graph.facets.size());
        struct Pending { int facet; SurfacePaintCellKey key; };
        std::vector<Pending> pending;
        size_t found = 0;
        for (int root = 0; root < m_orig_size_indices; ++root) {
            pending.push_back({root, surface_paint_root_cell_key(uint32_t(root))});
            while (!pending.empty()) {
                const auto item = pending.back(); pending.pop_back();
                if (item.facet < 0 || size_t(item.facet) >= m_triangles.size()) return false;
                const auto& tr = m_triangles[item.facet];
                if (!tr.valid()) return false;
                if (!tr.is_split()) {
                    if (index[item.facet] != UINT32_MAX) {
                        keys[index[item.facet]] = item.key;
                        ++found;
                    }
                    continue;
                }
                SurfacePaintSubdivision split;
                if (!surface_paint_subdivision_from_selector(tr.number_of_split_sides(), tr.special_side(), split)) return false;
                for (uint8_t child = 0; child < surface_paint_subdivision_child_count(split); ++child) {
                    SurfacePaintCellKey key;
                    const auto logical = SurfacePaintChild(child);
                    if (!surface_paint_child_cell_key(item.key, logical, key)) return false;
                    pending.push_back({tr.children[surface_paint_triangle_selector_child_index(logical)], key});
                }
            }
        }
        if (found != keys.size()) return false;
        out = std::move(keys);
        return true;
    } catch (const std::bad_alloc&) { return false; }
}

bool TriangleSelector::query_surface_paint_cell_at_hit(const FillRegionSeed& seed,
    SurfacePaintCellKey& out_key, EnforcerBlockerType& out_state, const char*& failure_stage) const
{
    SurfacePaintCellKey key;
    const int leaf = select_region_seed_leaf(seed, failure_stage, &key);
    if (leaf < 0)
        return false;
    out_key = key;
    out_state = m_triangles[leaf].get_state();
    return true;
}

// Region hit resolution stays in the original source-facet parameter domain.
// Legacy CPU containment keeps its existing behavior. Only the visited path is
// inspected here; connected Fill proves its complete forest before calling it.
int TriangleSelector::select_region_seed_leaf(const FillRegionSeed& seed, const char*& failure_stage,
    SurfacePaintCellKey* out_key) const
{
    failure_stage = "deferred_selector";
    if (has_deferred_state() || m_source_geometry_deferred)
        return -1;
    failure_stage = "input_hit";
    if (!seed.hit.allFinite())
        return -1;
    failure_stage = "source_facet";
    if (seed.source_facet < 0 || seed.source_facet >= m_orig_size_indices ||
        size_t(seed.source_facet) >= m_triangles.size() ||
        size_t(m_orig_size_indices) != m_mesh.its.indices.size())
        return -1;
    failure_stage = "source_geometry";
    const auto& root = m_triangles[seed.source_facet];
    if (!root.valid() || root.source_triangle != seed.source_facet)
        return -1;
    for (int vertex : root.verts_idxs)
        if (vertex < 0 || size_t(vertex) >= m_vertices.size() || !m_vertices[vertex].v.allFinite())
            return -1;
    const Vec3d a = m_vertices[root.verts_idxs[0]].v.cast<double>();
    const Vec3d b = m_vertices[root.verts_idxs[1]].v.cast<double>();
    const Vec3d c = m_vertices[root.verts_idxs[2]].v.cast<double>();
    const Vec3d point = seed.hit.cast<double>();
    const Vec3d e0 = b - a, e1 = c - a, original_delta = point - a;
    const Vec3d normal = e0.cross(e1);
    Eigen::Index axis = 0;
    const double determinant = normal.cwiseAbs().maxCoeff(&axis);
    if (!normal.allFinite() || determinant == 0.0)
        return -1;
    const int x = (int(axis) + 1) % 3, y = (int(axis) + 2) % 3;
    const double denominator = normal[axis];
    constexpr double roundoff = 16.0 * std::numeric_limits<double>::epsilon();
    Vec3d hit_error;
    for (int i = 0; i < 3; ++i) {
        const float value = seed.hit[i];
        const float below = std::nextafter(value, -std::numeric_limits<float>::infinity());
        const float above = std::nextafter(value, std::numeric_limits<float>::infinity());
        double ulp = 0.0;
        if (std::isfinite(below)) ulp = std::max(ulp, double(value) - double(below));
        if (std::isfinite(above)) ulp = std::max(ulp, double(above) - double(value));
        const double scale = std::max({std::abs(point[i]), std::abs(a[i]), std::abs(b[i]), std::abs(c[i])});
        hit_error[i] = 2.0 * ulp + roundoff * scale;
    }
    // Keep the legacy Gram test's orthogonal-projection semantics. The AABB
    // raycaster quantizes t to float before constructing the final hit, so a
    // new plane-distance gate would reject valid captured input. Bounds below
    // still reject a projection genuinely outside the frozen source facet.
    failure_stage = "source_plane";
    const double normal_squared = normal.squaredNorm();
    const double plane_parameter = original_delta.dot(normal) / normal_squared;
    const Vec3d delta = original_delta - normal * plane_parameter;
    if (!std::isfinite(plane_parameter) || !delta.allFinite())
        return -1;
    Vec3d projected_error = Vec3d::Zero();
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            const double coefficient = (i == j ? 1.0 : 0.0) - normal[i] * normal[j] / normal_squared;
            projected_error[i] += std::abs(coefficient) * hit_error[j];
        }
        projected_error[i] += roundoff * (std::abs(original_delta[i]) + std::abs(normal[i] * plane_parameter));
    }

    const auto cross2 = [x, y](const Vec3d& lhs, const Vec3d& rhs) {
        return lhs[x] * rhs[y] - lhs[y] * rhs[x];
    };
    const double v = cross2(delta, e1) / denominator;
    const double w = cross2(e0, delta) / denominator;
    Vec3d local(1.0 - v - w, v, w);
    if (!local.allFinite()) {
        failure_stage = "source_geometry";
        return -1;
    }
    const double denominator_error = roundoff *
        (std::abs(e0[x] * e1[y]) + std::abs(e0[y] * e1[x]));
    const double v_error = (std::abs(e1[y]) * projected_error[x] + std::abs(e1[x]) * projected_error[y] +
        roundoff * (std::abs(delta[x] * e1[y]) + std::abs(delta[y] * e1[x])) +
        std::abs(v) * denominator_error) / determinant;
    const double w_error = (std::abs(e0[x]) * projected_error[y] + std::abs(e0[y]) * projected_error[x] +
        roundoff * (std::abs(e0[x] * delta[y]) + std::abs(e0[y] * delta[x])) +
        std::abs(w) * denominator_error) / determinant;
    // Admit at most the propagated two-hit-ULP/double-roundoff envelope, capped
    // at one quarter of the finest supported barycentric grid interval. Inputs
    // requiring more correction fail closed; no child-level epsilon is added.
    constexpr double maximum_boundary_correction =
        1.0 / (4.0 * double(uint64_t{1u} << kSurfacePaintMaxLevel));
    const Vec3d tolerance(std::min(maximum_boundary_correction, v_error + w_error + roundoff),
        std::min(maximum_boundary_correction, v_error), std::min(maximum_boundary_correction, w_error));
    failure_stage = "source_bounds";
    for (int i = 0; i < 3; ++i)
        if (local[i] < -tolerance[i] || local[i] > 1.0 + tolerance[i])
            return -1;
    local = local.cwiseMax(0.0).cwiseMin(1.0);
    local /= local.sum();

    // Use the same dyadic child coordinates and closed-edge priority as
    // surface_paint_lookup_cell_key. No absolute area epsilon is used: at the
    // deepest level, 1e-12 area tolerance would cover 0.43% of a leaf's area.
    failure_stage = "parameter_tree";
    int facet = seed.source_facet;
    SurfacePaintCellKey key = surface_paint_root_cell_key(uint32_t(seed.source_facet));
    for (uint16_t depth = 0u;; ++depth) {
        if (facet < 0 || size_t(facet) >= m_triangles.size() || !m_triangles[facet].valid())
            return -1;
        const auto& triangle = m_triangles[facet];
        if (triangle.source_triangle != seed.source_facet)
            return -1;
        for (int vertex : triangle.verts_idxs)
            if (vertex < 0 || size_t(vertex) >= m_vertices.size() || !m_vertices[vertex].v.allFinite())
                return -1;
        if (!triangle.is_split()) {
            if (!surface_paint_state_code_is_valid(uint32_t(triangle.get_state()))) {
                failure_stage = "invalid_state";
                return -1;
            }
            if (out_key != nullptr) *out_key = key;
            failure_stage = "none";
            return facet;
        }
        SurfacePaintSubdivision split;
        const auto sides = triangle.number_of_split_sides();
        const auto special = triangle.special_side();
        if (depth == kSurfacePaintMaxLevel || !surface_paint_subdivision_from_selector(sides, special, split))
            return -1;
        const double a = local[special], b = local[(special + 1) % 3], c = local[(special + 2) % 3];
        SurfacePaintChild child;
        if (sides == 1) {
            if (b >= c) { child = SurfacePaintChild::Corner0; local = Vec3d(a, b - c, 2 * c); }
            else { child = SurfacePaintChild::Corner1; local = Vec3d(2 * b, c - b, a); }
        } else if (a >= .5) {
            child = SurfacePaintChild::Corner0;
            local = Vec3d(2 * a - 1, 2 * b, 2 * c);
        } else if (sides == 2) {
            if (a >= c) { child = SurfacePaintChild::Corner1; local = Vec3d(2 * (a - c), b - (a - c), 2 * c); }
            else { child = SurfacePaintChild::Corner2; local = Vec3d(b, c - a, 2 * a); }
        } else if (b >= .5) {
            child = SurfacePaintChild::Corner1;
            local = Vec3d(2 * a, 2 * b - 1, 2 * c);
        } else if (c >= .5) {
            child = SurfacePaintChild::Corner2;
            local = Vec3d(2 * b, 2 * c - 1, 2 * a);
        } else {
            child = SurfacePaintChild::Center;
            local = Vec3d(1 - 2 * c, 1 - 2 * a, 1 - 2 * b);
        }
        SurfacePaintCellKey child_key;
        if (!surface_paint_child_cell_key(key, child, child_key))
            return -1;
        key = child_key;
        facet = triangle.children[surface_paint_triangle_selector_child_index(child)];
    }
}

// Follow one edge up to its opposite sibling or source half-edge. Whole
// inherited edges keep their parameter interval; split edges map into the
// first or second half. The depth bound makes every endpoint an exact integer.
bool TriangleSelector::append_adaptive_edge_contacts(int facet, int edge, const std::vector<int>& parents,
    std::vector<int>& touching, size_t max_triangles) const
{
    constexpr int width = 1 << kSurfacePaintMaxLevel;
    int lo = 0, hi = width;
    const auto corner = [&](int node, int vertex) {
        const auto& v = m_triangles[node].verts_idxs;
        for (int i = 0; i < 3; ++i)
            if (v[i] == vertex) return i;
        return -1;
    };
    for (;;) {
        const auto& v = m_triangles[facet].verts_idxs;
        const int a = v[edge], b = v[(edge + 1) % 3];
        const int parent = parents[facet];
        int opposite = -1, opposite_edge = -1;
        bool reverse = true;
        if (parent < 0) {
            opposite = m_neighbors[facet][edge];
            if (opposite < 0) return true; // Boundary.
            if (opposite == facet) return false;
            const auto& other = m_triangles[opposite].verts_idxs;
            for (int i = 0; i < 3; ++i) {
                if (m_neighbors[opposite][i] != facet) continue;
                if (other[i] == b && other[(i + 1) % 3] == a) {
                    opposite_edge = i;
                    break;
                }
                if (other[i] == a && other[(i + 1) % 3] == b) {
                    opposite_edge = i;
                    reverse = false;
                    break;
                }
            }
            if (opposite_edge < 0) return false;
        } else {
            const auto& owner = m_triangles[parent];
            for (int i = 0; i <= owner.number_of_split_sides(); ++i) {
                const int sibling = owner.children[i];
                if (sibling == facet) continue;
                const int e = corner(sibling, b);
                if (e >= 0 && m_triangles[sibling].verts_idxs[(e + 1) % 3] == a) {
                    opposite = sibling;
                    opposite_edge = e;
                    break;
                }
            }
            if (opposite < 0) {
                const int start = corner(parent, a), end = corner(parent, b);
                if (start < 0 && end < 0) return false;
                edge = start >= 0 ? start : (end + 2) % 3;
                if (start < 0 || end < 0) {
                    const int offset = start < 0 ? width / 2 : 0;
                    lo = offset + lo / 2;
                    hi = offset + hi / 2;
                }
                facet = parent;
                continue;
            }
        }
        if (reverse) {
            const int old_lo = lo;
            lo = width - hi;
            hi = width - old_lo;
        }
        facet = opposite;
        edge = opposite_edge;
        break;
    }

    // Descend only into intervals with strictly positive overlap. Children
    // partition each boundary in the directed order of triangle_subtriangles.
    struct Span { int facet, edge, begin, end; };
    std::array<Span, kSurfacePaintMaxLevel + 1> stack;
    size_t count = 1;
    stack[0] = {facet, edge, 0, width};
    while (count > 0) {
        const auto span = stack[--count];
        const auto& t = m_triangles[span.facet];
        if (!t.is_split()) {
            if (touching.size() == max_triangles) return false;
            touching.push_back(span.facet);
            continue;
        }
        const int a = t.verts_idxs[span.edge], b = t.verts_idxs[(span.edge + 1) % 3];
        const auto children = triangle_subtriangles(t, a, b);
        const int middle = children.second < 0 ? span.end : (span.begin + span.end) / 2;
        if (children.second >= 0 && middle < hi) {
            const int end = corner(children.second, b);
            if (end < 0 || count == stack.size()) return false;
            stack[count++] = {children.second, (end + 2) % 3, middle, span.end};
        }
        if (lo < middle) {
            const int start = corner(children.first, a);
            if (start < 0 || count == stack.size()) return false;
            stack[count++] = {children.first, start, span.begin, middle};
        }
    }
    return true;
}

bool TriangleSelector::build_fill_region_cells(const std::vector<FillRegionSeed>& seeds,
    uint32_t target, float angle, uint64_t host_byte_budget, size_t max_cells,
    std::vector<SurfacePaintCellKey>& out, FillRegionCellsReport& report,
    const ClippingPlane& clipping) const
{
    report = {};
    const uint64_t started = PaintProfiling::timestamp_us();
    const auto finish = [&](bool ready, const char* reason) {
        report.reason = reason;
        report.total_us = PaintProfiling::timestamp_us() - started;
        return ready;
    };
    const auto fail = [&](const char* reason) { return finish(false, reason); };
    if (!surface_paint_state_code_is_valid(target) || !std::isfinite(angle))
        return fail("invalid_input");
    const bool clipping_active = clipping.is_active();
    // Keep finite zero/nonunit normals and the strict float half-space test;
    // normalizing or adding an epsilon would change the legacy bucket region.
    if (clipping_active && (!clipping.normal.allFinite() || !std::isfinite(clipping.offset)))
        return fail("invalid_clipping_plane");
    if (seeds.empty()) {
        report.seed_failure_stage = "empty_seeds";
        return fail("invalid_seed");
    }
    // Materializing a deferred selector would mutate the source and can use an
    // unbounded compatibility allocation. The caller must prove it exact first.
    if (has_deferred_state() || m_source_geometry_deferred)
        return fail("deferred_selector");
    const size_t nodes = m_triangles.size();
    if (m_orig_size_indices <= 0 || nodes >= size_t(INT_MAX) ||
        size_t(m_orig_size_indices) > nodes ||
        size_t(m_orig_size_indices) != m_mesh.its.indices.size() ||
        m_neighbors.size() != size_t(m_orig_size_indices) ||
        m_face_normals.size() != size_t(m_orig_size_indices))
        return fail("invalid_topology");
    for (size_t i = 0u; i < seeds.size(); ++i) {
        const auto& seed = seeds[i];
        if (seed.source_facet < 0 || seed.source_facet >= m_orig_size_indices || !seed.hit.allFinite()) {
            report.failed_seed_index = i;
            report.failed_seed_source_facet = seed.source_facet;
            report.seed_failure_stage = seed.hit.allFinite() ? "source_facet" : "input_hit";
            return fail("invalid_seed");
        }
    }

    constexpr uint64_t fixed_workspace = 4096u;
    constexpr uint64_t max_frontier_bytes = 64ull << 20;
    struct ValidateFrame { int facet; uint8_t next; };
    struct CompactFrame { int facet; uint8_t next; bool any; bool full; uint64_t count; };
    struct EmitFrame { int facet; uint8_t next; SurfacePaintCellKey key; };
    // Adaptive contact DFS adds at most one four-int span per level.
    static_assert((sizeof(ValidateFrame) + sizeof(CompactFrame) + sizeof(EmitFrame) + 4u * sizeof(int)) *
        (kSurfacePaintMaxLevel + 1u) < fixed_workspace);
    const auto add_bytes = [](uint64_t a, uint64_t b) {
        return b > UINT64_MAX - a ? UINT64_MAX : a + b;
    };
    const auto multiply_bytes = [](uint64_t count, uint64_t stride) {
        return stride != 0u && count > UINT64_MAX / stride ? UINT64_MAX : count * stride;
    };
    const auto admit = [&](uint64_t bytes) {
        report.required_workspace_bytes = std::max(report.required_workspace_bytes, bytes);
        if (bytes > host_byte_budget)
            return false;
        report.peak_workspace_bytes = std::max(report.peak_workspace_bytes, bytes);
        return true;
    };
    report.previous_output_bytes = multiply_bytes(out.capacity(), sizeof(SurfacePaintCellKey));
    const size_t words = (nodes + 63u) / 64u;
    const uint64_t planned_bitmaps = multiply_bytes(words, 2u * sizeof(uint64_t));
    const uint64_t planned_seed_leaves = multiply_bytes(seeds.size(), sizeof(int));
    uint64_t retained = add_bytes(report.previous_output_bytes, fixed_workspace);
    retained = add_bytes(add_bytes(retained, planned_bitmaps), planned_seed_leaves);
    if (!admit(retained))
        return fail("host_budget");
    try {
        std::vector<uint64_t> visited(words, 0u), selected(words, 0u);
        std::vector<int> seed_leaves;
        seed_leaves.reserve(seeds.size());
        report.seed_leaf_bytes = multiply_bytes(seed_leaves.capacity(), sizeof(int));
        report.bitmap_bytes = add_bytes(multiply_bytes(visited.capacity(), sizeof(uint64_t)),
            multiply_bytes(selected.capacity(), sizeof(uint64_t)));
        retained = add_bytes(add_bytes(report.previous_output_bytes, fixed_workspace),
            add_bytes(report.bitmap_bytes, report.seed_leaf_bytes));
        if (!admit(retained))
            return fail("host_budget");
        const auto marked = [](const std::vector<uint64_t>& bits, size_t index) {
            return (bits[index / 64u] & (uint64_t{1u} << (index % 64u))) != 0u;
        };
        const auto mark = [](std::vector<uint64_t>& bits, size_t index) {
            bits[index / 64u] |= uint64_t{1u} << (index % 64u);
        };

        // Validate the whole source forest before using either neighbor
        // recursion. Reuse visited as a unique-parent/cycle proof, then clear it
        // for the flood. Child ordinals are relative to this captured selector.
        const uint64_t validation_started = PaintProfiling::timestamp_us();
        bool adaptive = false;
        std::array<ValidateFrame, kSurfacePaintMaxLevel + 1u> validation;
        for (int root = 0; root < m_orig_size_indices; ++root) {
            if (!m_face_normals[root].allFinite())
                return fail("invalid_topology");
            for (int neighbor : m_neighbors[root])
                if (neighbor < -1 || neighbor >= m_orig_size_indices)
                    return fail("invalid_topology");
            size_t depth = 0u;
            validation[0] = {root, 0u};
            for (;;) {
                auto& frame = validation[depth];
                if (frame.next == 0u) {
                    if (frame.facet < 0 || size_t(frame.facet) >= nodes ||
                        marked(visited, size_t(frame.facet)))
                        return fail("invalid_topology");
                    const auto& triangle = m_triangles[frame.facet];
                    if (!triangle.valid() || triangle.source_triangle != root)
                        return fail("invalid_topology");
                    mark(visited, size_t(frame.facet));
                    for (int vertex : triangle.verts_idxs)
                        if (vertex < 0 || size_t(vertex) >= m_vertices.size() || !m_vertices[vertex].v.allFinite())
                            return fail("invalid_topology");
                    if (!triangle.is_split()) {
                        if (!surface_paint_state_code_is_valid(uint32_t(triangle.get_state())))
                            return fail("invalid_state");
                        if (depth == 0u)
                            break;
                        --depth;
                        continue;
                    }
                    SurfacePaintSubdivision split;
                    if (!surface_paint_subdivision_from_selector(triangle.number_of_split_sides(), triangle.special_side(), split))
                        return fail("unsupported_split");
                    adaptive |= split != SurfacePaintSubdivision::Red;
                    if (depth == kSurfacePaintMaxLevel)
                        return fail("unsupported_depth");
                }
                if (frame.next > m_triangles[frame.facet].number_of_split_sides()) {
                    if (depth == 0u)
                        break;
                    --depth;
                    continue;
                }
                const int child = m_triangles[frame.facet].children[frame.next++];
                validation[++depth] = {child, 0u};
            }
        }
        for (size_t i = 0u; i < nodes; ++i)
            if (m_triangles[i].valid() && !marked(visited, i))
                return fail("invalid_topology");
        report.validation_us = PaintProfiling::timestamp_us() - validation_started;
        std::fill(visited.begin(), visited.end(), 0u);
        const uint64_t seed_resolution_started = PaintProfiling::timestamp_us();
        bool changes_color = false;
        for (size_t i = 0u; i < seeds.size(); ++i) {
            const char* failure_stage = "none";
            const int leaf = select_region_seed_leaf(seeds[i], failure_stage);
            if (leaf < 0) {
                report.seed_resolution_us = PaintProfiling::timestamp_us() - seed_resolution_started;
                report.failed_seed_index = i;
                report.failed_seed_source_facet = seeds[i].source_facet;
                report.seed_failure_stage = failure_stage;
                return fail("invalid_seed");
            }
            seed_leaves.push_back(leaf);
            changes_color |= uint32_t(m_triangles[leaf].get_state()) != target;
        }
        report.seed_resolution_us = PaintProfiling::timestamp_us() - seed_resolution_started;
        if (!changes_color) {
            std::vector<SurfacePaintCellKey> empty;
            out.swap(empty);
            return finish(true, "no_change");
        }

        // These capacities are fixed independently of budget/hover failures.
        // Every enqueue marks visited immediately, so duplicates use no slots.
        // A midpoint edge at depth 16 can contain at most 2^16 leaf segments;
        // reserve three edges plus the three propagated legacy neighbors.
        const size_t frontier_capacity = size_t(std::min<uint64_t>(nodes, max_frontier_bytes / sizeof(uint32_t)));
        const size_t touching_capacity = 3u * std::min<size_t>(nodes, size_t{1u} << kSurfacePaintMaxLevel) + 3u;
        const uint64_t planned_neighbors = multiply_bytes(nodes, adaptive ? sizeof(int) : 2u * sizeof(Vec3i32));
        const uint64_t planned_frontier = multiply_bytes(frontier_capacity, sizeof(uint32_t));
        const uint64_t planned_touching = multiply_bytes(touching_capacity, sizeof(int));
        if (!admit(add_bytes(add_bytes(add_bytes(retained, planned_neighbors), planned_frontier), planned_touching)))
            return fail("host_budget");
        {
            const uint64_t neighbor_started = PaintProfiling::timestamp_us();
            decltype(precompute_all_neighbors()) neighbor_tables;
            std::vector<int> parents;
            if (adaptive) {
                parents.assign(nodes, -1);
                for (size_t node = 0; node < nodes; ++node) {
                    const auto& triangle = m_triangles[node];
                    if (!triangle.valid() || !triangle.is_split()) continue;
                    for (int child = 0; child <= triangle.number_of_split_sides(); ++child)
                        parents[triangle.children[child]] = int(node);
                }
                report.neighbor_bytes = multiply_bytes(parents.capacity(), sizeof(int));
            } else {
                neighbor_tables = precompute_all_neighbors();
                report.neighbor_bytes = add_bytes(multiply_bytes(neighbor_tables.first.capacity(), sizeof(Vec3i32)),
                    multiply_bytes(neighbor_tables.second.capacity(), sizeof(Vec3i32)));
            }
            report.neighbor_build_us = PaintProfiling::timestamp_us() - neighbor_started;
            std::vector<uint32_t> frontier(frontier_capacity);
            std::vector<int> touching;
            touching.reserve(touching_capacity);
            report.frontier_peak_bytes = multiply_bytes(frontier.capacity(), sizeof(uint32_t));
            const uint64_t live_bytes = add_bytes(add_bytes(add_bytes(retained, report.neighbor_bytes),
                report.frontier_peak_bytes), multiply_bytes(touching.capacity(), sizeof(int)));
            if (!admit(live_bytes))
                return fail("host_budget");
            const double angle_limit = (angle < 0.f ? -1. : cos(Geometry::deg2rad(angle))) - EPSILON;
            size_t head = 0u, tail = 0u, pending = 0u;
            const auto enqueue = [&](int facet) {
                if (pending == frontier.size())
                    return false;
                mark(visited, size_t(facet));
                mark(selected, size_t(facet));
                frontier[tail] = uint32_t(facet);
                tail = (tail + 1u) % frontier.size();
                ++pending;
                ++report.selected_leaves;
                ++report.visited_leaves;
                report.frontier_peak_nodes = std::max(report.frontier_peak_nodes, uint64_t(pending));
                return true;
            };
            const uint64_t selection_started = PaintProfiling::timestamp_us();
            for (const int leaf : seed_leaves) {
                const uint32_t state = uint32_t(m_triangles[leaf].get_state());
                if (state == target || marked(visited, size_t(leaf)))
                    continue;
                // Legacy bucket always admits the hit leaf, including one
                // crossing the plane; clipping only filters its neighbors.
                if (!enqueue(leaf))
                    return fail("frontier_budget");
                while (pending != 0u) {
                    const int facet = int(frontier[head]);
                    head = (head + 1u) % frontier.size();
                    --pending;
                    const auto& triangle = m_triangles[facet];
                    touching.clear();
                    if (adaptive) {
                        for (int edge = 0; edge < 3; ++edge)
                            if (!append_adaptive_edge_contacts(facet, edge, parents, touching, touching_capacity))
                                return fail("touching_budget_or_topology");
                    } else {
                        for (int edge = 0; edge < 3; ++edge)
                            if (!append_touching_subtriangles_bounded(neighbor_tables.first[facet](edge),
                                    triangle.verts_idxs[(edge + 1) % 3], triangle.verts_idxs[edge],
                                    touching, touching_capacity))
                                return fail("touching_budget_or_topology");
                        for (int neighbor : neighbor_tables.second[facet]) {
                            if (neighbor < -1 || (neighbor >= 0 && size_t(neighbor) >= nodes))
                                return fail("invalid_topology");
                            if (neighbor >= 0 && !m_triangles[neighbor].is_split()) {
                                if (touching.size() == touching_capacity)
                                    return fail("touching_budget_or_topology");
                                touching.push_back(neighbor);
                            }
                        }
                    }
                    for (int neighbor : touching) {
                        if (neighbor < 0 || size_t(neighbor) >= nodes ||
                            !m_triangles[neighbor].valid() || m_triangles[neighbor].is_split())
                            return fail("invalid_topology");
                        if (marked(visited, size_t(neighbor)) || uint32_t(m_triangles[neighbor].get_state()) != state)
                            continue;
                        if (clipping_active && is_facet_clipped(neighbor, clipping)) {
                            ++report.clipped_neighbor_rejections;
                            continue;
                        }
                        const auto& other = m_triangles[neighbor];
                        if (angle >= -EPSILON && std::clamp(m_face_normals[other.source_triangle].dot(
                                m_face_normals[triangle.source_triangle]), 0.f, 1.f) < angle_limit)
                            continue;
                        if (!enqueue(neighbor))
                            return fail("frontier_budget");
                    }
                }
            }
            report.selection_us = PaintProfiling::timestamp_us() - selection_started;
        } // Release both neighbor tables, the FIFO and touching scratch first.

        // First pass proves complete selected subtrees and counts the FINAL
        // output. A large all-selected subtree never transiently hits max_cells.
        const uint64_t compaction_started = PaintProfiling::timestamp_us();
        std::array<CompactFrame, kSurfacePaintMaxLevel + 1u> compact;
        uint64_t output_count = 0u;
        for (int root = 0; root < m_orig_size_indices; ++root) {
            size_t depth = 0u;
            compact[0] = {root, 0u, false, true, 0u};
            for (;;) {
                auto& frame = compact[depth];
                const auto& triangle = m_triangles[frame.facet];
                if (triangle.is_split() && frame.next <= triangle.number_of_split_sides()) {
                    const int child = triangle.children[frame.next++];
                    compact[++depth] = {child, 0u, false, true, 0u};
                    continue;
                }
                if (!triangle.is_split()) {
                    frame.full = frame.any = marked(selected, size_t(frame.facet));
                    frame.count = frame.any ? 1u : 0u;
                } else {
                    if (frame.full) {
                        mark(selected, size_t(frame.facet));
                        frame.count = 1u;
                    }
                    if (frame.any)
                        mark(visited, size_t(frame.facet));
                }
                const auto completed = frame;
                if (depth == 0u) {
                    output_count += completed.count;
                    break;
                }
                auto& parent = compact[--depth];
                parent.any |= completed.any;
                parent.full &= completed.full;
                parent.count += completed.count;
            }
            if (output_count > max_cells)
                return fail("cell_limit");
        }
        const uint64_t output_bytes = multiply_bytes(output_count, sizeof(SurfacePaintCellKey));
        if (!admit(add_bytes(retained, output_bytes)))
            return fail("host_budget");
        std::vector<SurfacePaintCellKey> candidate;
        candidate.reserve(size_t(output_count));
        report.output_capacity_bytes = multiply_bytes(candidate.capacity(), sizeof(SurfacePaintCellKey));
        if (!admit(add_bytes(retained, report.output_capacity_bytes)))
            return fail("host_budget");
        std::array<EmitFrame, kSurfacePaintMaxLevel + 1u> emission;
        for (int root = 0; root < m_orig_size_indices; ++root) {
            size_t depth = 0u;
            emission[0] = {root, 0u, surface_paint_root_cell_key(uint32_t(root))};
            for (;;) {
                auto& frame = emission[depth];
                if (!marked(visited, size_t(frame.facet)) || marked(selected, size_t(frame.facet))) {
                    if (marked(selected, size_t(frame.facet))) {
                        if (candidate.size() == size_t(output_count))
                            return fail("selection_invariant");
                        candidate.push_back(frame.key);
                    }
                    if (depth == 0u)
                        break;
                    --depth;
                    continue;
                }
                const auto& triangle = m_triangles[frame.facet];
                if (!triangle.is_split())
                    return fail("selection_invariant");
                if (frame.next > m_triangles[frame.facet].number_of_split_sides()) {
                    if (depth == 0u)
                        break;
                    --depth;
                    continue;
                }
                const auto child = SurfacePaintChild(frame.next++);
                SurfacePaintCellKey key;
                if (!surface_paint_child_cell_key(frame.key, child, key))
                    return fail("unsupported_depth");
                const int child_facet = triangle.children[surface_paint_triangle_selector_child_index(child)];
                emission[++depth] = {child_facet, 0u, key};
            }
        }
        if (candidate.size() != size_t(output_count))
            return fail("selection_invariant");
        report.output_cells = candidate.size();
        report.compaction_us = PaintProfiling::timestamp_us() - compaction_started;
        out.swap(candidate);
        return finish(true, out.empty() ? "no_change" : "ready");
    } catch (const std::bad_alloc&) {
        return fail("host_allocation");
    } catch (const std::length_error&) {
        return fail("host_budget");
    }
}

bool TriangleSelector::build_fill_region_graph(float angle, bool gap_analysis,
                                               uint64_t byte_budget, FillRegionGraph& out, bool topology_only) const
{
    ensure_state_materialized();
    if (!std::isfinite(angle) || m_triangles.size() >= UINT32_MAX)
        return false;
    size_t leaf_count = 0;
    for (const Triangle& tr : m_triangles)
        leaf_count += tr.valid() && !tr.is_split();
    if (leaf_count == 0 || leaf_count >= UINT32_MAX)
        return false;
    const bool immutable_simple = leaf_count == size_t(m_orig_size_indices) &&
        m_triangles.size() == size_t(m_orig_size_indices) && m_invalid_triangles == 0;
    // The simple path borrows immutable neighbors: only the compact map is
    // temporary. Other topologies also allocate two Vec3i32 neighbor tables.
    // Per leaf: facets/offsets (8), derived labels/heads/next (12), optional
    // states (4), optional gap area/neighbor state (12). Keep one leaf of slack.
    const uint64_t fixed_bytes = uint64_t(m_triangles.size()) * (immutable_simple ? 4u : 28u) +
        uint64_t(leaf_count + 1u) * (8u + 12u + (topology_only ? 4u : 0u) + (gap_analysis ? 12u : 0u));
    if (fixed_bytes > byte_budget)
        return false;
    try {
        const uint64_t graph_started_us = PaintProfiling::timestamp_us();
        uint64_t leaf_mapping_us = 0, neighbor_build_us = 0, symmetry_validation_us = 0;
        FillRegionGraph graph;
        graph.revision = fill_region_revision();
        graph.topology_revision = fill_region_topology_revision();
        graph.facets.reserve(leaf_count);
        graph.offsets.reserve(leaf_count + 1u);
        std::vector<uint32_t> compact(m_triangles.size(), UINT32_MAX);
        for (size_t i = 0; i < m_triangles.size(); ++i) {
            const Triangle& tr = m_triangles[i];
            if (tr.valid() && !tr.is_split()) {
                compact[i] = uint32_t(graph.facets.size());
                graph.facets.push_back(int(i));
            }
        }
        leaf_mapping_us = PaintProfiling::timestamp_us() - graph_started_us;
        if (gap_analysis) {
            graph.areas.resize(leaf_count);
            graph.neighbor_states.assign(leaf_count, UINT32_MAX);
        }
        if (topology_only)
            graph.states.resize(leaf_count);
        // The common initial/hover state has one unsplit valid leaf per source
        // facet. Its immutable face-neighbor table is already built by the
        // selector constructor; avoid recursively rebuilding two 8M-entry
        // tables on the first fill hover. Split/garbage-collected states retain
        // the exact legacy reconstruction below.
        std::vector<Vec3i32> generated_neighbors, generated_propagated;
        const std::vector<Vec3i32>* neighbors = &m_neighbors;
        const std::vector<Vec3i32>* propagated = &m_neighbors;
        if (!immutable_simple) {
            auto generated = precompute_all_neighbors();
            generated_neighbors = std::move(generated.first);
            generated_propagated = std::move(generated.second);
            neighbors = &generated_neighbors;
            propagated = &generated_propagated;
        }
        const double angle_limit = (angle < 0.f ? -1. : cos(Geometry::deg2rad(angle))) - EPSILON;
        std::vector<int> touching;
        std::vector<uint32_t> adjacent;
        for (size_t i = 0; i < leaf_count; ++i) {
            const int facet = graph.facets[i];
            const Triangle& tr = m_triangles[facet];
            touching.clear();
            adjacent.clear();
            if (immutable_simple) {
                for (int edge = 0; edge < 3; ++edge)
                    if ((*neighbors)[facet](edge) >= 0)
                        touching.push_back((*neighbors)[facet](edge));
            } else {
                for (int edge = 0; edge < 3; ++edge)
                    append_touching_subtriangles((*neighbors)[facet](edge),
                        tr.verts_idxs[(edge + 1) % 3], tr.verts_idxs[edge], touching);
            }
            if (!immutable_simple)
                for (int neighbor : (*propagated)[facet])
                    if (neighbor >= 0 && !m_triangles[neighbor].is_split())
                        touching.push_back(neighbor);
            for (int neighbor : touching) {
                if (neighbor < 0)
                    continue;
                if (size_t(neighbor) >= compact.size() || compact[neighbor] == UINT32_MAX)
                    return false;
                const Triangle& other = m_triangles[neighbor];
                if (!topology_only && other.get_state() != tr.get_state()) {
                    if (gap_analysis)
                        graph.neighbor_states[i] = std::min(graph.neighbor_states[i],
                                                          uint32_t(other.get_state()));
                    continue;
                }
                // Keep exactly the CPU bucket comparison, including its normal
                // clamp and EPSILON. Gap fill has no geometry-angle barrier.
                if (!gap_analysis && angle >= -EPSILON &&
                    std::clamp(m_face_normals[other.source_triangle].dot(
                        m_face_normals[tr.source_triangle]), 0.f, 1.f) < angle_limit)
                    continue;
                if (compact[neighbor] != i)
                    adjacent.push_back(compact[neighbor]);
            }
            std::sort(adjacent.begin(), adjacent.end());
            adjacent.erase(std::unique(adjacent.begin(), adjacent.end()), adjacent.end());
            const uint64_t needed = graph.neighbors.size() + uint64_t(adjacent.size());
            if (needed >= UINT32_MAX || fixed_bytes + needed * 4u > byte_budget)
                return false;
            if (needed > graph.neighbors.capacity()) {
                const uint64_t available = (byte_budget - fixed_bytes) / 4u - graph.neighbors.capacity();
                if (needed > available) return false;
                const uint64_t capacity = std::min(available,
                    std::max(needed, uint64_t(graph.neighbors.capacity()) * 2u + 1024u));
                graph.neighbors.reserve(size_t(capacity));
            }
            graph.offsets.push_back(uint32_t(graph.neighbors.size()));
            graph.neighbors.insert(graph.neighbors.end(), adjacent.begin(), adjacent.end());
            if (gap_analysis) {
                const Vec3f& a = m_vertices[tr.verts_idxs[0]].v;
                const Vec3f& b = m_vertices[tr.verts_idxs[1]].v;
                const Vec3f& c = m_vertices[tr.verts_idxs[2]].v;
                graph.areas[i] = std::abs((a - b).cross(a - c).norm()) / 2.;
                if (!std::isfinite(graph.areas[i]))
                    return false;
            }
        }
        neighbor_build_us = PaintProfiling::timestamp_us() - graph_started_us - leaf_mapping_us;
        graph.offsets.push_back(uint32_t(graph.neighbors.size()));
        // Union-find is only equivalent to the legacy reachability on a
        // symmetric graph. Exceptional/non-manifold directed adjacency stays CPU.
        for (uint32_t i = 0; i < leaf_count; ++i)
            for (uint32_t e = graph.offsets[i]; e < graph.offsets[i + 1u]; ++e) {
                const uint32_t j = graph.neighbors[e];
                if (!std::binary_search(graph.neighbors.begin() + graph.offsets[j],
                                        graph.neighbors.begin() + graph.offsets[j + 1u], i))
                    return false;
            }
        symmetry_validation_us = PaintProfiling::timestamp_us() - graph_started_us - leaf_mapping_us - neighbor_build_us;
        if (topology_only) {
            graph.validated_symmetric = true;
            graph.topology_owner = std::make_shared<const uint8_t>(0);
            if (!refresh_fill_region_graph_states(graph))
                return false;
        }
        if (topology_only)
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_fill_graph result=ready"
                    << " topology_revision=" << fill_region_topology_revision()
                    << " leaf_mapping_us=" << leaf_mapping_us
                    << " neighbor_build_us=" << neighbor_build_us
                    << " symmetry_validation_us=" << symmetry_validation_us
                    << " leaf_nodes=" << graph.facets.size()
                    << " csr_edges=" << graph.neighbors.size()
                    << " total_us=" << PaintProfiling::timestamp_us() - graph_started_us;
            });
        out = std::move(graph);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool TriangleSelector::refresh_fill_region_graph_states(FillRegionGraph& graph) const
{
    auto invalidate = [&]() {
        graph.revision = 0;
        graph.topology_revision = 0;
        graph.topology_owner.reset();
        graph.validated_symmetric = false;
        graph.states.clear();
        graph.neighbor_states.clear();
        return false;
    };
    try {
        // Materialization can allocate too. Its failure must revoke the graph's
        // qualification just like validation failure.
        ensure_state_materialized();
        if (!graph.validated_symmetric || !graph.topology_owner ||
            graph.states.size() != graph.facets.size() ||
            graph.topology_revision != fill_region_topology_revision() || graph.facets.empty() ||
            graph.offsets.size() != graph.facets.size() + 1u || graph.offsets.front() != 0u ||
            graph.offsets.back() != graph.neighbors.size() ||
            (graph.areas.empty() ? !graph.neighbor_states.empty() :
                graph.areas.size() != graph.facets.size() || graph.neighbor_states.size() != graph.facets.size()))
            return invalidate();
        // Validate every span and leaf before writing any state. The remaining
        // refresh uses only existing uint32_t buffers, without allocation or
        // throwing operations, so an invalid tail cannot leave a partial value.
        for (size_t i = 0; i < graph.facets.size(); ++i) {
            const int facet = graph.facets[i];
            if (facet < 0 || size_t(facet) >= m_triangles.size() ||
                (i != 0u && graph.facets[i - 1u] >= facet) ||
                !m_triangles[facet].valid() || m_triangles[facet].is_split() ||
                graph.offsets[i] > graph.offsets[i + 1u] || graph.offsets[i + 1u] > graph.neighbors.size())
                return invalidate();
            for (uint32_t e = graph.offsets[i]; e < graph.offsets[i + 1u]; ++e)
                if (graph.neighbors[e] >= graph.facets.size())
                    return invalidate();
        }
        for (size_t i = 0; i < graph.facets.size(); ++i)
            graph.states[i] = uint32_t(m_triangles[graph.facets[i]].get_state());
        if (!graph.areas.empty()) {
            std::fill(graph.neighbor_states.begin(), graph.neighbor_states.end(), UINT32_MAX);
            for (size_t i = 0; i < graph.facets.size(); ++i)
                for (uint32_t e = graph.offsets[i]; e < graph.offsets[i + 1u]; ++e) {
                    const uint32_t j = graph.neighbors[e];
                    if (graph.states[j] != graph.states[i])
                        graph.neighbor_states[i] = std::min(graph.neighbor_states[i], graph.states[j]);
                }
        }
        graph.revision = fill_region_revision();
        return true;
    } catch (const std::bad_alloc&) {
        return invalidate();
    }
}
void TriangleSelector::seed_fill_select_triangles(const Vec3f &hit, int facet_start, const Transform3d& trafo_no_translate,
                                                  const ClippingPlane &clp, float seed_fill_angle, float highlight_by_angle_deg,
                                                  bool force_reselection)
{
    ensure_state_materialized();
    assert(facet_start < m_orig_size_indices);

    // Recompute seed fill only if the cursor is pointing on facet unselected by seed fill or a clipping plane is active.
    if (int start_facet_idx = select_unsplit_triangle(hit, facet_start); start_facet_idx >= 0 && m_triangles[start_facet_idx].is_selected_by_seed_fill() && !force_reselection && !clp.is_active())
        return;

    this->seed_fill_unselect_all_triangles();

    std::vector<bool> visited(m_triangles.size(), false);
    std::queue<int>   facet_queue;
    facet_queue.push(facet_start);

    const double facet_angle_limit     = cos(Geometry::deg2rad(seed_fill_angle)) - EPSILON;
    const float  highlight_angle_limit = -cos(Geometry::deg2rad(highlight_by_angle_deg));

    // Depth-first traversal of neighbors of the face hit by the ray thrown from the mouse cursor.
    while (!facet_queue.empty()) {
        int current_facet = facet_queue.front();
        facet_queue.pop();

        const Vec3f &facet_normal = m_face_normals[m_triangles[current_facet].source_triangle];
        Matrix3f     normal_matrix  = static_cast<Matrix3f>(trafo_no_translate.matrix().block(0, 0, 3, 3).inverse().transpose().cast<float>());
        float        world_normal_z = (normal_matrix * facet_normal).normalized().z();
        if (!visited[current_facet] && (highlight_by_angle_deg == 0.f || world_normal_z < highlight_angle_limit)) {
            if (m_triangles[current_facet].is_split()) {
                for (int split_triangle_idx = 0; split_triangle_idx <= m_triangles[current_facet].number_of_split_sides(); ++split_triangle_idx) {
                    assert(split_triangle_idx < int(m_triangles[current_facet].children.size()));
                    assert(m_triangles[current_facet].children[split_triangle_idx] < int(m_triangles.size()));
                    if (int child = m_triangles[current_facet].children[split_triangle_idx]; !visited[child])
                        // Child triangle shares normal with its parent. Select it.
                        facet_queue.push(child);
                }
            } else
                m_triangles[current_facet].select_by_seed_fill();

            if (current_facet < m_orig_size_indices)
                // Propagate over the original triangles.
                for (int neighbor_idx : m_neighbors[current_facet]) {
                    assert(neighbor_idx >= -1);
                    if (neighbor_idx >= 0 && !visited[neighbor_idx] && !is_facet_clipped(neighbor_idx, clp)) {
                        // Check if neighbour_facet_idx is satisfies angle in seed_fill_angle and append it to facet_queue if it do.
                        const Vec3f &n1 = m_face_normals[m_triangles[neighbor_idx].source_triangle];
                        const Vec3f &n2 = m_face_normals[m_triangles[current_facet].source_triangle];
                        if (std::clamp(n1.dot(n2), 0.f, 1.f) >= facet_angle_limit)
                            facet_queue.push(neighbor_idx);
                    }
                }
        }
        visited[current_facet] = true;
    }
}

void TriangleSelector::precompute_all_neighbors_recursive(const int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated, std::vector<Vec3i32> &neighbors_out, std::vector<Vec3i32> &neighbors_propagated_out) const
{
    ensure_state_materialized();
    assert(facet_idx < int(m_triangles.size()));

    const Triangle *tr = &m_triangles[facet_idx];
    if (!tr->valid())
        return;

    neighbors_out[facet_idx]            = neighbors;
    neighbors_propagated_out[facet_idx] = neighbors_propagated;
    if (tr->is_split()) {
        assert(this->verify_triangle_neighbors(*tr, neighbors));

        int num_of_children = tr->number_of_split_sides() + 1;
        if (num_of_children != 1) {
            for (int i = 0; i < num_of_children; ++i) {
                assert(i < int(tr->children.size()));
                assert(tr->children[i] < int(m_triangles.size()));
                // Recursion, deep first search over the children of this triangle.
                // All children of this triangle were created by splitting a single source triangle of the original mesh.
                const Vec3i32 child_neighbors = this->child_neighbors(*tr, neighbors, i);
                this->precompute_all_neighbors_recursive(tr->children[i], child_neighbors,
                                                         this->child_neighbors_propagated(*tr, neighbors_propagated, i, child_neighbors), neighbors_out,
                                                         neighbors_propagated_out);
            }
        }
    }
}

std::pair<std::vector<Vec3i32>, std::vector<Vec3i32>> TriangleSelector::precompute_all_neighbors() const
{
    ensure_state_materialized();
    std::vector<Vec3i32> neighbors(m_triangles.size(), Vec3i32(-1, -1, -1));
    std::vector<Vec3i32> neighbors_propagated(m_triangles.size(), Vec3i32(-1, -1, -1));
    for (int facet_idx = 0; facet_idx < this->m_orig_size_indices; ++facet_idx) {
        neighbors[facet_idx]            = m_neighbors[facet_idx];
        neighbors_propagated[facet_idx] = neighbors[facet_idx];
        assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors[facet_idx]));
        if (m_triangles[facet_idx].is_split())
            this->precompute_all_neighbors_recursive(facet_idx, neighbors[facet_idx], neighbors_propagated[facet_idx], neighbors, neighbors_propagated);
    }
    return std::make_pair(std::move(neighbors), std::move(neighbors_propagated));
}

// It appends all triangles that are touching the edge (vertexi, vertexj) of the triangle.
// It doesn't append the triangles that are touching the triangle only by part of the edge that means the triangles are from lower depth.
void TriangleSelector::append_touching_subtriangles(int itriangle, int vertexi, int vertexj, std::vector<int> &touching_subtriangles_out) const
{
    const bool appended = append_touching_subtriangles_bounded(itriangle, vertexi, vertexj,
        touching_subtriangles_out, touching_subtriangles_out.max_size());
    assert(appended);
    (void)appended;
}

bool TriangleSelector::append_touching_subtriangles_bounded(int itriangle, int vertexi, int vertexj,
    std::vector<int>& touching_subtriangles_out, size_t max_triangles) const
{
    if (itriangle == -1)
        return true;
    if (itriangle < 0 || size_t(itriangle) >= m_triangles.size() || !m_triangles[itriangle].valid())
        return false;
    const auto process_subtriangle = [&](int subtriangle_idx, Partition partition) {
        if (subtriangle_idx < 0 || size_t(subtriangle_idx) >= m_triangles.size() || !m_triangles[subtriangle_idx].valid())
            return false;
        if (!m_triangles[subtriangle_idx].is_split()) {
            if (touching_subtriangles_out.size() >= max_triangles)
                return false;
            touching_subtriangles_out.emplace_back(subtriangle_idx);
            return true;
        }
        const int midpoint = triangle_midpoint(itriangle, vertexi, vertexj);
        return midpoint != -1 ?
            append_touching_subtriangles_bounded(subtriangle_idx,
                partition == Partition::First ? vertexi : midpoint,
                partition == Partition::First ? midpoint : vertexj,
                touching_subtriangles_out, max_triangles) :
            append_touching_subtriangles_bounded(subtriangle_idx, vertexi, vertexj,
                touching_subtriangles_out, max_triangles);
    };
    const auto touching = triangle_subtriangles(itriangle, vertexi, vertexj);
    return (touching.first == -1 || process_subtriangle(touching.first, Partition::First)) &&
        (touching.second == -1 || process_subtriangle(touching.second, Partition::Second));
}

// It appends all edges that are touching the edge (vertexi, vertexj) of the triangle and are not selected by seed fill
// It doesn't append the edges that are touching the triangle only by part of the edge that means the triangles are from lower depth.
void TriangleSelector::append_touching_edges(int itriangle, int vertexi, int vertexj, std::vector<Vec2i32> &touching_edges_out) const
{
    if (itriangle == -1)
        return;

    auto process_subtriangle = [this, &itriangle, &vertexi, &vertexj, &touching_edges_out](const int subtriangle_idx, Partition partition) -> void {
        assert(subtriangle_idx != -1);
        if (!m_triangles[subtriangle_idx].is_split()) {
            if (!m_triangles[subtriangle_idx].is_selected_by_seed_fill()) {
                int midpoint = this->triangle_midpoint(itriangle, vertexi, vertexj);
                if (partition == Partition::First && midpoint != -1) {
                    touching_edges_out.emplace_back(vertexi, midpoint);
                } else if (partition == Partition::First && midpoint == -1) {
                    touching_edges_out.emplace_back(vertexi, vertexj);
                } else {
                    assert(midpoint != -1 && partition == Partition::Second);
                    touching_edges_out.emplace_back(midpoint, vertexj);
                }
            }
        } else if (int midpoint = this->triangle_midpoint(itriangle, vertexi, vertexj); midpoint != -1)
            append_touching_edges(subtriangle_idx, partition == Partition::First ? vertexi : midpoint, partition == Partition::First ? midpoint : vertexj,
                                  touching_edges_out);
        else
            append_touching_edges(subtriangle_idx, vertexi, vertexj, touching_edges_out);
    };

    std::pair<int, int> touching = this->triangle_subtriangles(itriangle, vertexi, vertexj);
    if (touching.first != -1)
        process_subtriangle(touching.first, Partition::First);

    if (touching.second != -1)
        process_subtriangle(touching.second, Partition::Second);
}

// BBS: add seed_fill_angle parameter
void TriangleSelector::bucket_fill_select_triangles(const Vec3f& hit, int facet_start, const ClippingPlane &clp, float seed_fill_angle, bool propagate, bool force_reselection)
{
    ensure_state_materialized();
    int start_facet_idx = select_unsplit_triangle(hit, facet_start);
    assert(start_facet_idx != -1);
    // Recompute bucket fill only if the cursor is pointing on facet unselected by bucket fill or a clipping plane is active.
    if (start_facet_idx == -1 || (m_triangles[start_facet_idx].is_selected_by_seed_fill() && !force_reselection && !clp.is_active()))
        return;

    assert(!m_triangles[start_facet_idx].is_split());
    EnforcerBlockerType start_facet_state = m_triangles[start_facet_idx].get_state();
    this->seed_fill_unselect_all_triangles();

    if (!propagate) {
        m_triangles[start_facet_idx].select_by_seed_fill();
        return;
    }

    // seed_fill_angle < 0.f to disable edge detection
    const double facet_angle_limit = (seed_fill_angle < 0.f ? -1.f : cos(Geometry::deg2rad(seed_fill_angle))) - EPSILON;

    auto get_all_touching_triangles = [this](int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated) -> std::vector<int> {
        assert(facet_idx != -1 && facet_idx < int(m_triangles.size()));
        assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));
        std::vector<int> touching_triangles;
        Vec3i32            vertices = {m_triangles[facet_idx].verts_idxs[0], m_triangles[facet_idx].verts_idxs[1], m_triangles[facet_idx].verts_idxs[2]};
        append_touching_subtriangles(neighbors(0), vertices(1), vertices(0), touching_triangles);
        append_touching_subtriangles(neighbors(1), vertices(2), vertices(1), touching_triangles);
        append_touching_subtriangles(neighbors(2), vertices(0), vertices(2), touching_triangles);

        for (int neighbor_idx : neighbors_propagated)
            if (neighbor_idx != -1 && !m_triangles[neighbor_idx].is_split())
                touching_triangles.emplace_back(neighbor_idx);

        return touching_triangles;
    };

    auto [neighbors, neighbors_propagated] = this->precompute_all_neighbors();
    std::vector<bool>  visited(m_triangles.size(), false);
    std::queue<int>    facet_queue;

    facet_queue.push(start_facet_idx);
    while (!facet_queue.empty()) {
        int current_facet = facet_queue.front();
        facet_queue.pop();
        assert(!m_triangles[current_facet].is_split());

        if (!visited[current_facet]) {
            m_triangles[current_facet].select_by_seed_fill();

            std::vector<int> touching_triangles = get_all_touching_triangles(current_facet, neighbors[current_facet], neighbors_propagated[current_facet]);
            for(const int tr_idx : touching_triangles) {
                if (tr_idx < 0 || visited[tr_idx] || m_triangles[tr_idx].get_state() != start_facet_state || is_facet_clipped(tr_idx, clp))
                    continue;

                const Vec3f& n1 = m_face_normals[m_triangles[tr_idx].source_triangle];
                const Vec3f& n2 = m_face_normals[m_triangles[current_facet].source_triangle];
                if (seed_fill_angle >= -EPSILON && std::clamp(n1.dot(n2), 0.f, 1.f) < facet_angle_limit)
                    continue;

                assert(!m_triangles[tr_idx].is_split());
                facet_queue.push(tr_idx);
            }
        }

        visited[current_facet] = true;
    }
}

// Selects either the whole triangle (discarding any children it had), or divides
// the triangle recursively, selecting just subtriangles truly inside the circle.
// This is done by an actual recursive call. Returns false if the triangle is
// outside the cursor.
// Called by select_patch() and by itself.
bool TriangleSelector::select_triangle(int facet_idx, EnforcerBlockerType type, bool triangle_splitting, bool red_refinement)
{
    assert(facet_idx < int(m_triangles.size()));

    if (! m_triangles[facet_idx].valid())
        return false;

    Vec3i32 neighbors = m_neighbors[facet_idx];
    assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));

    if (! select_triangle_recursive(facet_idx, neighbors, type, triangle_splitting, red_refinement))
        return false;
    // GPU Paint integration: notify the authoritative mirror of this source facet.
    mark_paint_source_facet_changed(m_triangles[facet_idx].source_triangle);

    // In case that all children are leafs and have the same state now,
    // they may be removed and substituted by the parent triangle.
    remove_useless_children(facet_idx);

#ifdef EXPENSIVE_DEBUG_CHECKS
    // Make sure that we did not lose track of invalid triangles.
    assert(m_invalid_triangles == std::count_if(m_triangles.begin(), m_triangles.end(),
               [](const Triangle& tr) { return ! tr.valid(); }));
#endif // EXPENSIVE_DEBUG_CHECKS

    // Do garbage collection maybe?
    if (2*m_invalid_triangles > int(m_triangles.size()))
        garbage_collect();

    return true;
}

// Return child of itriangle at a CCW oriented side (vertexi, vertexj), either first or 2nd part.
// If the side sharing (vertexi, vertexj) is not split, return -1.
int TriangleSelector::neighbor_child(const Triangle &tr, int vertexi, int vertexj, Partition partition) const
{
    if (tr.number_of_split_sides() == 0)
        // If this triangle is not split, then there is no upper / lower subtriangle sharing the edge.
        return -1;

    // Find the triangle edge.
    int edge = tr.verts_idxs[0] == vertexi ? 0 : tr.verts_idxs[1] == vertexi ? 1 : 2;
    assert(tr.verts_idxs[edge] == vertexi);
    assert(tr.verts_idxs[next_idx_modulo(edge, 3)] == vertexj);

    int child_idx;
    if (tr.number_of_split_sides() == 1) {
        if (edge != next_idx_modulo(tr.special_side(), 3))
            // A child may or may not be split at this side.
            return this->neighbor_child(m_triangles[tr.children[edge == tr.special_side() ? 0 : 1]], vertexi, vertexj, partition);
        child_idx = partition == Partition::First ? 0 : 1;
    } else if (tr.number_of_split_sides() == 2) {
        if (edge == next_idx_modulo(tr.special_side(), 3))
            // A child may or may not be split at this side.
            return this->neighbor_child(m_triangles[tr.children[2]], vertexi, vertexj, partition);
        child_idx = edge == tr.special_side() ?
            (partition == Partition::First ? 0 : 1) :
            (partition == Partition::First ? 2 : 0);
    } else {
        assert(tr.number_of_split_sides() == 3);
        assert(tr.special_side() == 0);
        switch(edge) {
        case 0:  child_idx = partition == Partition::First ? 0 : 1; break;
        case 1:  child_idx = partition == Partition::First ? 1 : 2; break;
        default: assert(edge == 2);
                 child_idx = partition == Partition::First ? 2 : 0; break;
        }
    }
    return tr.children[child_idx];
}

// Return child of itriangle at a CCW oriented side (vertexi, vertexj), either first or 2nd part.
// If itriangle == -1 or if the side sharing (vertexi, vertexj) is not split, return -1.
int TriangleSelector::neighbor_child(int itriangle, int vertexi, int vertexj, Partition partition) const
{
    return itriangle == -1 ? -1 : this->neighbor_child(m_triangles[itriangle], vertexi, vertexj, partition);
}

std::pair<int, int> TriangleSelector::triangle_subtriangles(int itriangle, int vertexi, int vertexj) const
{
    return itriangle == -1 ? std::make_pair(-1, -1) : Slic3r::TriangleSelector::triangle_subtriangles(m_triangles[itriangle], vertexi, vertexj);
}

std::pair<int, int> TriangleSelector::triangle_subtriangles(const Triangle &tr, int vertexi, int vertexj)
{
    if (tr.number_of_split_sides() == 0)
        // If this triangle is not split, then there is no subtriangles touching the edge.
        return std::make_pair(-1, -1);

    // Find the triangle edge.
    int edge = tr.verts_idxs[0] == vertexi ? 0 : tr.verts_idxs[1] == vertexi ? 1 : 2;
    assert(tr.verts_idxs[edge] == vertexi);
    assert(tr.verts_idxs[next_idx_modulo(edge, 3)] == vertexj);

    if (tr.number_of_split_sides() == 1) {
        return edge == next_idx_modulo(tr.special_side(), 3) ? std::make_pair(tr.children[0], tr.children[1]) :
                                                                     std::make_pair(tr.children[edge == tr.special_side() ? 0 : 1], -1);
    } else if (tr.number_of_split_sides() == 2) {
        return edge == next_idx_modulo(tr.special_side(), 3) ? std::make_pair(tr.children[2], -1) :
               edge == tr.special_side()                           ? std::make_pair(tr.children[0], tr.children[1]) :
                                                                     std::make_pair(tr.children[2], tr.children[0]);
    } else {
        assert(tr.number_of_split_sides() == 3);
        assert(tr.special_side() == 0);
        return edge == 0 ? std::make_pair(tr.children[0], tr.children[1]) :
               edge == 1 ? std::make_pair(tr.children[1], tr.children[2]) :
                           std::make_pair(tr.children[2], tr.children[0]);
    }

    return std::make_pair(-1, -1);
}

// Return existing midpoint of CCW oriented side (vertexi, vertexj).
// If itriangle == -1 or if the side sharing (vertexi, vertexj) is not split, return -1.
int TriangleSelector::triangle_midpoint(const Triangle &tr, int vertexi, int vertexj) const
{
    if (tr.number_of_split_sides() == 0)
        // If this triangle is not split, then there is no upper / lower subtriangle sharing the edge.
        return -1;

    // Find the triangle edge.
    int edge = tr.verts_idxs[0] == vertexi ? 0 : tr.verts_idxs[1] == vertexi ? 1 : 2;
    assert(tr.verts_idxs[edge] == vertexi);
    assert(tr.verts_idxs[next_idx_modulo(edge, 3)] == vertexj);

    if (tr.number_of_split_sides() == 1) {
        return edge == next_idx_modulo(tr.special_side(), 3) ?
            m_triangles[tr.children[0]].verts_idxs[2] :
            this->triangle_midpoint(m_triangles[tr.children[edge == tr.special_side() ? 0 : 1]], vertexi, vertexj);
    } else if (tr.number_of_split_sides() == 2) {
        return edge == next_idx_modulo(tr.special_side(), 3) ?
                    this->triangle_midpoint(m_triangles[tr.children[2]], vertexi, vertexj) :
               edge == tr.special_side() ?
                    m_triangles[tr.children[0]].verts_idxs[1] :
                    m_triangles[tr.children[1]].verts_idxs[2];
    } else {
        assert(tr.number_of_split_sides() == 3);
        assert(tr.special_side() == 0);
        return
            (edge == 0) ? m_triangles[tr.children[0]].verts_idxs[1] :
            (edge == 1) ? m_triangles[tr.children[1]].verts_idxs[2] :
                          m_triangles[tr.children[2]].verts_idxs[2];
    }
}

// Return existing midpoint of CCW oriented side (vertexi, vertexj).
// If itriangle == -1 or if the side sharing (vertexi, vertexj) is not split, return -1.
int TriangleSelector::triangle_midpoint(int itriangle, int vertexi, int vertexj) const
{
    return itriangle == -1 ? -1 : this->triangle_midpoint(m_triangles[itriangle], vertexi, vertexj);
}

int TriangleSelector::triangle_midpoint_or_allocate(int itriangle, int vertexi, int vertexj)
{
    int midpoint = this->triangle_midpoint(itriangle, vertexi, vertexj);
    if (midpoint == -1) {
        Vec3f c = 0.5f * (m_vertices[vertexi].v + m_vertices[vertexj].v);
#ifdef EXPENSIVE_DEBUG_CHECKS
        // Verify that the vertex is really a new one.
        auto it = std::find_if(m_vertices.begin(), m_vertices.end(), [c](const Vertex &v) {
            return v.ref_cnt > 0 && (v.v - c).norm() < EPSILON; });
        assert(it == m_vertices.end());
#endif // EXPENSIVE_DEBUG_CHECKS
        // Allocate a new vertex, possibly reusing the free list.
        if (m_free_vertices_head == -1) {
            // Allocate a new vertex.
            midpoint = int(m_vertices.size());
            m_vertices.emplace_back(c);
        } else {
            // Reuse a vertex from the free list.
            assert(m_free_vertices_head >= -1 && m_free_vertices_head < int(m_vertices.size()));
            midpoint = m_free_vertices_head;
            memcpy(&m_free_vertices_head, &m_vertices[midpoint].v[0], sizeof(m_free_vertices_head));
            assert(m_free_vertices_head >= -1 && m_free_vertices_head < int(m_vertices.size()));
            m_vertices[midpoint].v = c;
        }
        assert(m_vertices[midpoint].ref_cnt == 0);
    } else {
#ifndef NDEBUG
        Vec3f c1 = 0.5f * (m_vertices[vertexi].v + m_vertices[vertexj].v);
        Vec3f c2 = m_vertices[midpoint].v;
        float d = (c2 - c1).norm();
        assert(std::abs(d) < EPSILON);
#endif // NDEBUG
        assert(m_vertices[midpoint].ref_cnt > 0);
    }
    return midpoint;
}

// Return neighbors of ith child of a triangle given neighbors of the triangle.
// Returns -1 if such a neighbor does not exist at all, or it does not exist
// at the same depth as the ith child.
// Using the same splitting strategy as TriangleSelector::split_triangle()
Vec3i32 TriangleSelector::child_neighbors(const Triangle &tr, const Vec3i32 &neighbors, int child_idx) const
{
    assert(this->verify_triangle_neighbors(tr, neighbors));

    assert(child_idx >= 0 && child_idx <= tr.number_of_split_sides());
    int   i = tr.special_side();
    int   j = next_idx_modulo(i, 3);
    int   k = next_idx_modulo(j, 3);

    Vec3i32 out;
    switch (tr.number_of_split_sides()) {
    case 1:
        switch (child_idx) {
        case 0:
            out(0) = neighbors(i);
            out(1) = this->neighbor_child(neighbors(j), tr.verts_idxs[k], tr.verts_idxs[j], Partition::Second);
            out(2) = tr.children[1];
            break;
        default:
            assert(child_idx == 1);
            out(0) = this->neighbor_child(neighbors(j), tr.verts_idxs[k], tr.verts_idxs[j], Partition::First);
            out(1) = neighbors(k);
            out(2) = tr.children[0];
            break;
        }
        break;

    case 2:
        switch (child_idx) {
        case 0:
            out(0) = this->neighbor_child(neighbors(i), tr.verts_idxs[j], tr.verts_idxs[i], Partition::Second);
            out(1) = tr.children[1];
            out(2) = this->neighbor_child(neighbors(k), tr.verts_idxs[i], tr.verts_idxs[k], Partition::First);
            break;
        case 1:
            assert(child_idx == 1);
            out(0) = this->neighbor_child(neighbors(i), tr.verts_idxs[j], tr.verts_idxs[i], Partition::First);
            out(1) = tr.children[2];
            out(2) = tr.children[0];
            break;
        default:
            assert(child_idx == 2);
            out(0) = neighbors(j);
            out(1) = this->neighbor_child(neighbors(k), tr.verts_idxs[i], tr.verts_idxs[k], Partition::Second);
            out(2) = tr.children[1];
            break;
        }
        break;

    case 3:
        assert(tr.special_side() == 0);
        switch (child_idx) {
        case 0:
            out(0) = this->neighbor_child(neighbors(0), tr.verts_idxs[1], tr.verts_idxs[0], Partition::Second);
            out(1) = tr.children[3];
            out(2) = this->neighbor_child(neighbors(2), tr.verts_idxs[0], tr.verts_idxs[2], Partition::First);
            break;
        case 1:
            out(0) = this->neighbor_child(neighbors(0), tr.verts_idxs[1], tr.verts_idxs[0], Partition::First);
            out(1) = this->neighbor_child(neighbors(1), tr.verts_idxs[2], tr.verts_idxs[1], Partition::Second);
            out(2) = tr.children[3];
            break;
        case 2:
            out(0) = this->neighbor_child(neighbors(1), tr.verts_idxs[2], tr.verts_idxs[1], Partition::First);
            out(1) = this->neighbor_child(neighbors(2), tr.verts_idxs[0], tr.verts_idxs[2], Partition::Second);
            out(2) = tr.children[3];
            break;
        default:
            assert(child_idx == 3);
            out(0) = tr.children[1];
            out(1) = tr.children[2];
            out(2) = tr.children[0];
            break;
        }
        break;

    default:
        assert(false);
    }

    assert(this->verify_triangle_neighbors(tr, neighbors));
    assert(this->verify_triangle_neighbors(m_triangles[tr.children[child_idx]], out));
    return out;
}

// Return neighbors of the ith child of a triangle given neighbors of the triangle.
// If such a neighbor doesn't exist, return the neighbor from the previous depth.
Vec3i32 TriangleSelector::child_neighbors_propagated(const Triangle &tr, const Vec3i32 &neighbors_propagated, int child_idx, const Vec3i32 &child_neighbors) const
{
    int i = tr.special_side();
    int j = next_idx_modulo(i, 3);
    int k = next_idx_modulo(j, 3);

    Vec3i32 out = child_neighbors;
    auto  replace_if_not_exists = [&out, &neighbors_propagated](int index_to_replace, int neighbor_idx) {
        if (out(index_to_replace) == -1)
            out(index_to_replace) = neighbors_propagated(neighbor_idx);
    };

    switch (tr.number_of_split_sides()) {
    case 1:
        switch (child_idx) {
        case 0:
            replace_if_not_exists(0, i);
            replace_if_not_exists(1, j);
            break;
        default:
            assert(child_idx == 1);
            replace_if_not_exists(0, j);
            replace_if_not_exists(1, k);
            break;
        }
        break;

    case 2:
        switch (child_idx) {
        case 0:
            replace_if_not_exists(0, i);
            replace_if_not_exists(2, k);
            break;
        case 1:
            assert(child_idx == 1);
            replace_if_not_exists(0, i);
            break;
        default:
            assert(child_idx == 2);
            replace_if_not_exists(0, j);
            replace_if_not_exists(1, k);
            break;
        }
        break;

    case 3:
        assert(tr.special_side() == 0);
        switch (child_idx) {
        case 0:
            replace_if_not_exists(0, 0);
            replace_if_not_exists(2, 2);
            break;
        case 1:
            replace_if_not_exists(0, 0);
            replace_if_not_exists(1, 1);
            break;
        case 2:
            replace_if_not_exists(0, 1);
            replace_if_not_exists(1, 2);
            break;
        default:
            assert(child_idx == 3);
            break;
        }
        break;

    default: assert(false);
    }

    return out;
}

bool TriangleSelector::select_triangle_recursive(int facet_idx, const Vec3i32 &neighbors, EnforcerBlockerType type, bool triangle_splitting, bool red_refinement)
{
    assert(facet_idx < int(m_triangles.size()));

    Triangle* tr = &m_triangles[facet_idx];
    if (! tr->valid())
        return false;

    assert(this->verify_triangle_neighbors(*tr, neighbors));

    int num_of_inside_vertices = m_cursor->vertices_inside(*tr, m_vertices);

    if (num_of_inside_vertices == 0
     && ! m_cursor->is_pointer_in_triangle(*tr, m_vertices)
     && ! m_cursor->is_edge_inside_cursor(*tr, m_vertices))
        return false;

    if (num_of_inside_vertices == 3) {
        // dump any subdivision and select whole triangle
        undivide_triangle(facet_idx);
        tr->set_state(type);
    } else {
        // the triangle is partially inside, let's recursively divide it
        // (if not already) and try selecting its children.

        if (! tr->is_split() && tr->get_state() == type) {
            // This is leaf triangle that is already of correct type as a whole.
            // No need to split, all children would end up selected anyway.
            return true;
        }

        if (triangle_splitting)
            split_triangle(facet_idx, neighbors, red_refinement,
                m_cursor->uniform_scaling ? nullptr : &m_cursor->trafo);
        else if (!m_triangles[facet_idx].is_split())
            m_triangles[facet_idx].set_state(type);
        tr = &m_triangles[facet_idx]; // might have been invalidated by split_triangle().

        int num_of_children = tr->number_of_split_sides() + 1;
        if (num_of_children != 1) {
            for (int i=0; i<num_of_children; ++i) {
                assert(i < int(tr->children.size()));
                assert(tr->children[i] < int(m_triangles.size()));
                // Recursion, deep first search over the children of this triangle.
                // All children of this triangle were created by splitting a single source triangle of the original mesh.
                select_triangle_recursive(tr->children[i], this->child_neighbors(*tr, neighbors, i), type, triangle_splitting, red_refinement);
                tr = &m_triangles[facet_idx]; // might have been invalidated
            }
        }
    }

    return true;
}

void TriangleSelector::set_facet(int facet_idx, EnforcerBlockerType state)
{
    ensure_state_materialized();
    assert(facet_idx < m_orig_size_indices);
    undivide_triangle(facet_idx);
    assert(! m_triangles[facet_idx].is_split());
    if (m_triangles[facet_idx].get_state() != state) {
        m_triangles[facet_idx].set_state(state);
        mark_paint_source_facet_changed(facet_idx);
    }
}

void TriangleSelector::split_triangle_to_uniform_depth(int facet_idx, const Vec3i32& neighbors, uint32_t remaining_depth)
{
    if (remaining_depth == 0u)
        return;

    assert(facet_idx >= 0 && facet_idx < int(m_triangles.size()));
    Triangle* tr = &m_triangles[facet_idx];
    if (!tr->valid())
        return;

    assert(this->verify_triangle_neighbors(*tr, neighbors));

    if (!tr->is_split()) {
        const EnforcerBlockerType old_state = tr->get_state();
        mark_paint_source_facet_changed(tr->source_triangle);
        tr->set_division(3, 0);
        perform_split(facet_idx, neighbors, old_state);
        tr = &m_triangles[facet_idx]; // perform_split() may reallocate m_triangles
    }

    if (remaining_depth <= 1u)
        return;

    assert(tr->is_split());
    assert(tr->number_of_split_sides() == 3);

    std::array<int, 4> child_triangles {};
    std::array<Vec3i32, 4> child_neighbor_sets {};
    for (int child_idx = 0; child_idx < 4; ++child_idx) {
        child_triangles[child_idx] = tr->children[child_idx];
        child_neighbor_sets[child_idx] = child_neighbors(*tr, neighbors, child_idx);
    }

    for (int child_idx = 0; child_idx < 4; ++child_idx)
        split_triangle_to_uniform_depth(child_triangles[child_idx], child_neighbor_sets[child_idx], remaining_depth - 1u);
}

bool TriangleSelector::import_source_facet_micro_cells(int facet_idx, uint32_t subdivision_level, const std::vector<SourceFacetMicroCellState>& cell_states)
{
    if (facet_idx < 0 || facet_idx >= m_orig_size_indices || cell_states.empty())
        return false;
    if (subdivision_level == 0u || (subdivision_level & (subdivision_level - 1u)) != 0u)
        return false;

    const uint64_t expected_cell_count = static_cast<uint64_t>(subdivision_level) * static_cast<uint64_t>(subdivision_level);
    if (cell_states.size() != expected_cell_count)
        return false;

    const EnforcerBlockerType first_state = cell_states.front().state;
    const bool all_same_state = std::all_of(cell_states.begin(), cell_states.end(), [first_state](const SourceFacetMicroCellState& cell) {
        return cell.state == first_state;
    });
    if (all_same_state) {
        set_facet(facet_idx, first_state);
        return true;
    }

    undivide_triangle(facet_idx);

    uint32_t depth = 0u;
    for (uint32_t level = subdivision_level; level > 1u; level >>= 1u)
        ++depth;
    split_triangle_to_uniform_depth(facet_idx, m_neighbors[facet_idx], depth);

    std::vector<int> leaf_triangles;
    get_leaf_triangles_for_source_facet(facet_idx, leaf_triangles);
    if (leaf_triangles.size() != cell_states.size()) {
        undivide_triangle(facet_idx);
        return false;
    }

    std::vector<int> assigned_leafs;
    assigned_leafs.reserve(cell_states.size());
    for (const SourceFacetMicroCellState& cell : cell_states) {
        Vec3f barycentric = cell.barycentric_center;
        barycentric.x() = std::max(0.0f, barycentric.x());
        barycentric.y() = std::max(0.0f, barycentric.y());
        barycentric.z() = std::max(0.0f, barycentric.z());
        const float barycentric_sum = barycentric.x() + barycentric.y() + barycentric.z();
        if (barycentric_sum <= 0.0f) {
            undivide_triangle(facet_idx);
            return false;
        }
        barycentric /= barycentric_sum;

        const int leaf_idx = select_unsplit_triangle_at_barycentric(barycentric, facet_idx);
        if (leaf_idx < 0 || leaf_idx >= int(m_triangles.size())) {
            undivide_triangle(facet_idx);
            return false;
        }

        Triangle& leaf = m_triangles[leaf_idx];
        if (!leaf.valid() || leaf.is_split()) {
            undivide_triangle(facet_idx);
            return false;
        }

        assigned_leafs.emplace_back(leaf_idx);
        if (leaf.get_state() != cell.state) {
            leaf.set_state(cell.state);
            mark_paint_source_facet_changed(leaf.source_triangle);
        }
    }

    std::sort(assigned_leafs.begin(), assigned_leafs.end());
    assigned_leafs.erase(std::unique(assigned_leafs.begin(), assigned_leafs.end()), assigned_leafs.end());
    if (assigned_leafs.size() != cell_states.size()) {
        undivide_triangle(facet_idx);
        return false;
    }

    remove_useless_children(facet_idx);
    return true;
}

TriangleSelector::SourceFacetMicroCellImportResult TriangleSelector::import_source_facet_micro_cells_detailed(
    int facet_idx, uint32_t subdivision_level, const std::vector<SourceFacetMicroCellState>& cell_states)
{
    SourceFacetMicroCellImportResult result;
    if (facet_idx < 0 || facet_idx >= m_orig_size_indices) {
        result.error = SourceFacetMicroCellImportError::InvalidFacet;
        return result;
    }
    if (subdivision_level == 0u || (subdivision_level & (subdivision_level - 1u)) != 0u) {
        result.error = SourceFacetMicroCellImportError::InvalidSubdivision;
        return result;
    }

    const uint64_t expected_cell_count = static_cast<uint64_t>(subdivision_level) * subdivision_level;
    if (cell_states.empty() || cell_states.size() != expected_cell_count) {
        result.error = SourceFacetMicroCellImportError::CellCountMismatch;
        return result;
    }

    for (size_t cell_idx = 0; cell_idx < cell_states.size(); ++cell_idx) {
        const SourceFacetMicroCellState& cell = cell_states[cell_idx];
        const int state = static_cast<int>(cell.state);
        if (state < static_cast<int>(EnforcerBlockerType::NONE) ||
            state > static_cast<int>(EnforcerBlockerType::ExtruderMax)) {
            result.error = SourceFacetMicroCellImportError::InvalidState;
            result.first_failed_cell = cell_idx;
            return result;
        }
        if (!cell.barycentric_center.allFinite() || cell.barycentric_center.sum() <= 0.0f) {
            result.error = SourceFacetMicroCellImportError::InvalidBarycentric;
            result.first_failed_cell = cell_idx;
            return result;
        }
    }

    result.success = import_source_facet_micro_cells(facet_idx, subdivision_level, cell_states);
    result.error = result.success ? SourceFacetMicroCellImportError::None :
                                    SourceFacetMicroCellImportError::LeafLookupFailed;
    return result;
}

TriangleSelector::SourceFacetMicroCellImportResult TriangleSelector::diagnose_source_facet_micro_cells(
    int facet_idx,
    uint32_t subdivision_level,
    const std::vector<SourceFacetMicroCellState>& cell_states) const
{
    SourceFacetMicroCellImportResult result;
    if (facet_idx < 0 || facet_idx >= m_orig_size_indices) {
        result.error = SourceFacetMicroCellImportError::InvalidFacet;
        return result;
    }
    if (subdivision_level == 0u || (subdivision_level & (subdivision_level - 1u)) != 0u) {
        result.error = SourceFacetMicroCellImportError::InvalidSubdivision;
        return result;
    }

    const uint64_t expected_cell_count = static_cast<uint64_t>(subdivision_level) * subdivision_level;
    result.expected_leaf_count = static_cast<size_t>(expected_cell_count);
    if (cell_states.empty() || cell_states.size() != expected_cell_count) {
        result.error = SourceFacetMicroCellImportError::CellCountMismatch;
        result.actual_leaf_count = cell_states.size();
        return result;
    }

    // The probe is intentionally isolated. A failed commit is allowed to spend
    // extra CPU time here because no diagnostic mutation may reach the formal
    // selector or its pending notification queues.
    TriangleSelector probe(m_mesh, m_edge_limit);
    probe.deserialize(serialize());
    probe.m_edge_limit_sqr = m_edge_limit_sqr;
    probe.undivide_triangle(facet_idx);

    uint32_t depth = 0u;
    for (uint32_t level = subdivision_level; level > 1u; level >>= 1u)
        ++depth;
    probe.split_triangle_to_uniform_depth(facet_idx, probe.m_neighbors[facet_idx], depth);

    std::vector<int> leaf_triangles;
    probe.get_leaf_triangles_for_source_facet(facet_idx, leaf_triangles);
    result.actual_leaf_count = leaf_triangles.size();
    if (result.actual_leaf_count != result.expected_leaf_count) {
        result.error = SourceFacetMicroCellImportError::LeafCountMismatch;
        return result;
    }

    std::vector<int> leaf_owner(probe.m_triangles.size(), -1);

    for (size_t cell_idx = 0; cell_idx < cell_states.size(); ++cell_idx) {
        const SourceFacetMicroCellState& cell = cell_states[cell_idx];
        Vec3f barycentric = cell.barycentric_center;
        if (!barycentric.allFinite()) {
            result.error = SourceFacetMicroCellImportError::InvalidBarycentric;
            result.first_failed_cell = cell_idx;
            result.first_failed_barycentric = cell.barycentric_center;
            return result;
        }
        barycentric.x() = std::max(0.0f, barycentric.x());
        barycentric.y() = std::max(0.0f, barycentric.y());
        barycentric.z() = std::max(0.0f, barycentric.z());
        const float barycentric_sum = barycentric.sum();
        if (barycentric_sum <= 0.0f) {
            result.error = SourceFacetMicroCellImportError::InvalidBarycentric;
            result.first_failed_cell = cell_idx;
            result.first_failed_barycentric = cell.barycentric_center;
            return result;
        }
        barycentric /= barycentric_sum;

        const int leaf_idx = probe.select_unsplit_triangle_at_barycentric(barycentric, facet_idx);
        if (leaf_idx < 0 || leaf_idx >= int(probe.m_triangles.size()) ||
            !probe.m_triangles[leaf_idx].valid() || probe.m_triangles[leaf_idx].is_split()) {
            result.error = SourceFacetMicroCellImportError::LeafLookupFailed;
            result.first_failed_cell = cell_idx;
            result.failed_leaf_idx = leaf_idx;
            result.first_failed_barycentric = barycentric;
            return result;
        }
        if (leaf_owner[static_cast<size_t>(leaf_idx)] >= 0) {
            result.error = SourceFacetMicroCellImportError::DuplicateLeaf;
            result.first_failed_cell = cell_idx;
            result.duplicate_leaf_idx = leaf_idx;
            result.first_failed_barycentric = barycentric;
            return result;
        }
        leaf_owner[static_cast<size_t>(leaf_idx)] = static_cast<int>(cell_idx);
    }

    result.success = true;
    return result;
}

TriangleSelector::SourceFacetMicroCellBatchImportResult TriangleSelector::import_source_facet_micro_cells_atomic(
    const std::vector<SourceFacetMicroCellImport>& imports)
{
    ensure_state_materialized();
    SourceFacetMicroCellBatchImportResult result;
    if (imports.empty()) {
        result.success = true;
        return result;
    }

    // deserialize() reconstructs only logical paint state. Copy the pending
    // notification queues and profiling state explicitly so candidate success
    // has the same observable side effects as sequential imports, while failure
    // cannot leak any candidate mutation into this selector.
    TriangleSelector candidate(m_mesh, m_edge_limit);
    candidate.deserialize(serialize());
    candidate.m_edge_limit_sqr = m_edge_limit_sqr;
    candidate.m_old_cursor_radius_sqr = m_old_cursor_radius_sqr;
    candidate.m_paint_op_stats = m_paint_op_stats;
    candidate.m_pending_paint_changed_source_facets = m_pending_paint_changed_source_facets;
    candidate.m_pending_paint_changed_source_facet_mask = m_pending_paint_changed_source_facet_mask;
    candidate.m_pending_render_changed_source_facets = m_pending_render_changed_source_facets;
    candidate.m_pending_render_changed_source_facet_mask = m_pending_render_changed_source_facet_mask;

    for (size_t import_idx = 0; import_idx < imports.size(); ++import_idx) {
        const SourceFacetMicroCellImport& import = imports[import_idx];
        const SourceFacetMicroCellImportResult facet_result = candidate.import_source_facet_micro_cells_detailed(
            import.facet_idx, import.subdivision_level, import.cell_states);
        if (!facet_result.success) {
            const SourceFacetMicroCellImportResult diagnostic = diagnose_source_facet_micro_cells(
                import.facet_idx, import.subdivision_level, import.cell_states);
            const SourceFacetMicroCellImportResult& failure = diagnostic.success ? facet_result : diagnostic;
            result.error = failure.error;
            result.first_failed_import = import_idx;
            result.first_failed_facet = import.facet_idx;
            result.first_failed_cell = failure.first_failed_cell;
            result.facet_result = failure;
            return result;
        }
    }

    ++m_fill_region_revision;
    ++m_fill_region_topology_revision;
    m_vertices = std::move(candidate.m_vertices);
    m_triangles = std::move(candidate.m_triangles);
    m_invalid_triangles = candidate.m_invalid_triangles;
    m_orig_size_vertices = candidate.m_orig_size_vertices;
    m_orig_size_indices = candidate.m_orig_size_indices;
    m_paint_op_stats = candidate.m_paint_op_stats;
    m_old_cursor_radius_sqr = candidate.m_old_cursor_radius_sqr;
    m_pending_paint_changed_source_facets = std::move(candidate.m_pending_paint_changed_source_facets);
    m_pending_paint_changed_source_facet_mask = std::move(candidate.m_pending_paint_changed_source_facet_mask);
    m_pending_render_changed_source_facets = std::move(candidate.m_pending_render_changed_source_facets);
    m_pending_render_changed_source_facet_mask = std::move(candidate.m_pending_render_changed_source_facet_mask);
    m_free_triangles_head = candidate.m_free_triangles_head;
    m_free_vertices_head = candidate.m_free_vertices_head;
    result.success = true;
    return result;
}
TriangleSelector::FacetSubdivisionResult TriangleSelector::set_facets_with_subdivision(
    const std::vector<int> &facet_indices,
    const FacetSubdivisionEvaluator &evaluator,
    size_t node_budget,
    double relative_error_limit,
    double absolute_error_epsilon,
    int max_depth,
    const FacetSubdivisionCancelCallback &cancel)
{
    ensure_state_materialized();
    struct Candidate {
        int root_idx;
        int facet_idx;
        Vec3i32 neighbors;
        int depth;
        FacetSubdivisionMeasurement measurement;
    };
    struct CandidateCompare {
        bool operator()(const Candidate &lhs, const Candidate &rhs) const
        {
            if (lhs.measurement.error_area != rhs.measurement.error_area)
                return lhs.measurement.error_area < rhs.measurement.error_area;
            if (lhs.root_idx != rhs.root_idx)
                return lhs.root_idx > rhs.root_idx;
            return lhs.facet_idx > rhs.facet_idx;
        }
    };

    auto triangle_vertices = [this](int facet_idx) {
        const Triangle &tr = m_triangles[facet_idx];
        return std::array<Vec3f, 3> {
            m_vertices[tr.verts_idxs[0]].v,
            m_vertices[tr.verts_idxs[1]].v,
            m_vertices[tr.verts_idxs[2]].v
        };
    };
    auto normalize_measurement = [](FacetSubdivisionMeasurement measurement) {
        measurement.surface_area = std::max(0.0, measurement.surface_area);
        measurement.error_area = std::clamp(measurement.error_area, 0.0, measurement.surface_area);
        return measurement;
    };

    FacetSubdivisionResult result;
    std::priority_queue<Candidate, std::vector<Candidate>, CandidateCompare> candidates;
    for (int facet_idx : facet_indices) {
        if (facet_idx < 0 || facet_idx >= m_orig_size_indices)
            continue;
        // Reprojection may replace a complete subtree, including equal-state
        // roots. Invalidate both consumers before its first possible mutation.
        mark_paint_source_facet_changed(facet_idx);
        undivide_triangle(facet_idx);
        FacetSubdivisionMeasurement measurement =
            normalize_measurement(evaluator(facet_idx, triangle_vertices(facet_idx)));
        m_triangles[facet_idx].set_state(measurement.dominant_state);
        result.surface_area += measurement.surface_area;
        result.error_area += measurement.error_area;
        if (measurement.error_area > 0.0)
            candidates.push({facet_idx, facet_idx, m_neighbors[facet_idx], 0, measurement});
    }

    const double target_error = std::max(
        absolute_error_epsilon, relative_error_limit * result.surface_area);
    size_t iterations_since_cancel_check = 0;
    while (!candidates.empty() && result.error_area > target_error) {
        // Poll the cancel callback periodically (not every iteration, to keep the
        // per-node overhead negligible). A boundary-heavy face can push millions of
        // candidates, so this bounds worst-case latency to react to cancellation.
        if (cancel && ++iterations_since_cancel_check >= 1024) {
            iterations_since_cancel_check = 0;
            if (cancel()) {
                result.canceled = true;
                break;
            }
        }
        Candidate candidate = candidates.top();
        candidates.pop();
        if (candidate.depth >= max_depth) {
            result.depth_limit_reached = true;
            continue;
        }
        if (node_budget < 4) {
            result.node_budget_exhausted = true;
            break;
        }

        Triangle &triangle = m_triangles[candidate.facet_idx];
        assert(triangle.valid() && !triangle.is_split());
        assert(this->verify_triangle_neighbors(triangle, candidate.neighbors));
        result.error_area = std::max(0.0, result.error_area - candidate.measurement.error_area);
        node_budget -= 4;
        result.nodes_created += 4;
        triangle.set_division(3, 0);
        perform_split(candidate.facet_idx, candidate.neighbors, candidate.measurement.dominant_state);

        for (int child_idx = 0; child_idx < 4; ++child_idx) {
            const Triangle &parent = m_triangles[candidate.facet_idx];
            const int child = parent.children[child_idx];
            const Vec3i32 neighbors = this->child_neighbors(parent, candidate.neighbors, child_idx);
            FacetSubdivisionMeasurement measurement =
                normalize_measurement(evaluator(candidate.root_idx, triangle_vertices(child)));
            m_triangles[child].set_state(measurement.dominant_state);
            result.error_area += measurement.error_area;
            if (measurement.error_area > 0.0)
                candidates.push({candidate.root_idx, child, neighbors, candidate.depth + 1, measurement});
        }
    }

    for (int facet_idx : facet_indices)
        if (facet_idx >= 0 && facet_idx < m_orig_size_indices)
            remove_useless_children(facet_idx);
    result.error_area = std::clamp(result.error_area, 0.0, result.surface_area);
    return result;
}

std::array<Vec3f, 3> TriangleSelector::facet_vertices(int facet_idx) const
{
    const Triangle &tr = m_triangles[facet_idx];
    return {
        m_vertices[tr.verts_idxs[0]].v,
        m_vertices[tr.verts_idxs[1]].v,
        m_vertices[tr.verts_idxs[2]].v
    };
}

// Cancel is polled once per this many visited nodes: the callback reaches a mutex and an
// atomic through two std::function hops, so polling per node would cost more than the
// coverage tests it is guarding, while polling only per seed leaves a whole subdivision
// tree of AABB traversals between two checks.
static constexpr size_t RegionPaintCancelPollInterval = 256;

bool TriangleSelector::region_paint_canceled(RegionPaintContext &ctx)
{
    if (!ctx.cancel || ++ ctx.steps_since_cancel_check < RegionPaintCancelPollInterval)
        return false;
    ctx.steps_since_cancel_check = 0;
    if (!ctx.cancel())
        return false;
    ctx.result.canceled = true;
    return true;
}

TriangleSelector::RegionPaintResult TriangleSelector::paint_region(
    const std::vector<int>        &start_facets,
    const RegionCoverageEvaluator &coverage,
    EnforcerBlockerType            new_state,
    float                          edge_limit,
    size_t                         node_budget,
    int                            max_depth,
    const FacetSubdivisionCancelCallback &cancel,
    const std::vector<char>       *paintable_facets,
    const Transform3f             *trafo)
{
    return this->paint_region(start_facets, coverage, new_state, edge_limit,
                              node_budget, max_depth, cancel, paintable_facets,
                              trafo, RegionRefinementPolicy::Adaptive);
}

TriangleSelector::RegionPaintResult TriangleSelector::paint_region(
    const std::vector<int>        &start_facets,
    const RegionCoverageEvaluator &coverage,
    EnforcerBlockerType            new_state,
    float                          edge_limit,
    size_t                         node_budget,
    int                            max_depth,
    const FacetSubdivisionCancelCallback &cancel,
    const std::vector<char>       *paintable_facets,
    const Transform3f             *trafo,
    RegionRefinementPolicy         refinement)
{
    if (!coverage || m_orig_size_indices == 0)
        return RegionPaintResult();
    ensure_state_materialized();

    // Restore on the way out: every caller today owns a throw-away selector, but select_patch()
    // only refreshes the limit when the cursor radius changed, so leaking ours into a long-lived
    // selector would silently alter the next brush stroke. m_old_cursor_radius_sqr is left alone
    // on purpose - it is select_patch()'s own cache and touching it would defeat that refresh.
    const float saved_edge_limit_sqr = m_edge_limit_sqr;
    ScopeGuard  restore_edge_limit([this, saved_edge_limit_sqr]() { m_edge_limit_sqr = saved_edge_limit_sqr; });
    this->set_edge_limit(edge_limit);

    RegionPaintContext ctx { coverage, cancel, trafo, new_state, max_depth, node_budget, refinement };

    const auto paintable = [this, paintable_facets](int facet) {
        return facet >= 0 && facet < m_orig_size_indices &&
               (paintable_facets == nullptr || (*paintable_facets)[facet] != 0);
    };

    // Breadth-first walk over the original faces, seeded with every face the
    // region may touch. Mirrors select_patch()'s neighbor walk, minus the camera
    // visibility test: a re-projected region has no viewing direction, so nothing
    // is occluded. The walk lets a coarse seed set still reach the whole region.
    std::vector<char> visited(m_orig_size_indices, 0);
    std::vector<int>  facets_to_check;
    facets_to_check.reserve(start_facets.size() + 16);
    for (int facet : start_facets)
        if (paintable(facet))
            facets_to_check.emplace_back(facet);

    for (int head = 0; head < int(facets_to_check.size()); ++head) {
        const int facet = facets_to_check[head];
        if (visited[facet])
            continue;
        visited[facet] = 1;
        if (region_paint_canceled(ctx))
            return ctx.result;
        if (!m_triangles[facet].valid())
            continue;
        const bool painted = this->paint_region_recursive(facet, m_neighbors[facet], 0, ctx);
        // A canceled temporary selector can already contain painted children.
        // Retire both mirrors even when cancellation returns before compaction.
        if (painted)
            mark_paint_source_facet_changed(facet);
        if (ctx.result.canceled)
            return ctx.result;
        if (!painted)
            continue;

        ++ ctx.result.facets_touched;
        // Children that all ended up with the same state collapse back into the
        // parent, so a region interior costs a single node no matter how deep the
        // refinement had to go along its boundary.
        remove_useless_children(facet);
        for (int neighbor : m_neighbors[facet])
            if (paintable(neighbor) && !visited[neighbor])
                facets_to_check.emplace_back(neighbor);
        if (ctx.result.node_budget_exhausted)
            break;
    }

    if (2 * m_invalid_triangles > int(m_triangles.size()))
        garbage_collect();
    return ctx.result;
}

bool TriangleSelector::paint_region_recursive(int                 facet_idx,
                                             const Vec3i32        &neighbors,
                                             int                 depth,
                                             RegionPaintContext &ctx)
{
    assert(facet_idx < int(m_triangles.size()));
    if (!m_triangles[facet_idx].valid())
        return false;

    // Polled here rather than only per seed: one coarse seed can carry a whole subdivision
    // tree, and every level below costs an AABB traversal inside coverage().
    if (region_paint_canceled(ctx))
        return false;

    const RegionCoverage region_coverage = ctx.coverage(this->facet_vertices(facet_idx));
    if (region_coverage == RegionCoverage::None)
        return false;

    if (region_coverage == RegionCoverage::Full) {
        // Fully inside the region: discard any subdivision and paint as a whole.
        undivide_triangle(facet_idx);
        m_triangles[facet_idx].set_state(ctx.new_state);
        return true;
    }

    // Partially covered, so the region boundary crosses this triangle. Refine and
    // recurse; split_triangle() refuses to split sides already at the edge-length
    // floor, which is what terminates the recursion.
    Triangle *tr = &m_triangles[facet_idx];
    if (!tr->is_split()) {
        const bool budget_left = ctx.result.nodes_created + 4 <= ctx.node_budget;
        if (!budget_left)
            ctx.result.node_budget_exhausted = true;
        if (depth >= ctx.max_depth || !budget_left) {
            // Conservative rule: contact wins once refinement has to stop, so a
            // feature thinner than the leaf is preserved rather than eroded.
            tr->set_state(ctx.new_state);
            return true;
        }
        split_triangle(facet_idx, neighbors,
                       ctx.refinement == RegionRefinementPolicy::FullRed, ctx.trafo);
        tr = &m_triangles[facet_idx]; // might have been invalidated by split_triangle()
        if (!tr->is_split()) {
            // Every side is already at the edge-length floor.
            tr->set_state(ctx.new_state);
            return true;
        }
        ctx.result.nodes_created += size_t(tr->number_of_split_sides()) + 1;
    }

    const int num_of_children = tr->number_of_split_sides() + 1;
    for (int i = 0; i < num_of_children; ++i) {
        assert(i < int(tr->children.size()));
        assert(tr->children[i] < int(m_triangles.size()));
        this->paint_region_recursive(tr->children[i], this->child_neighbors(*tr, neighbors, i), depth + 1, ctx);
        // The caller discards the whole selector on cancel, so leaving this subtree half
        // refined is fine; what matters is not walking the rest of it.
        if (ctx.result.canceled)
            return true;
        tr = &m_triangles[facet_idx]; // might have been invalidated
    }
    return true;
}

// called by select_patch()->select_triangle()...select_triangle()
// to decide which sides of the triangle to split and to actually split it calling set_division() and perform_split().
void TriangleSelector::split_triangle(int facet_idx, const Vec3i32 &neighbors, bool red_refinement,
    const Transform3f *trafo)
{
    if (m_triangles[facet_idx].is_split()) {
        // The triangle is divided already.
        return;
    }

    Triangle* tr = &m_triangles[facet_idx];
    assert(this->verify_triangle_neighbors(*tr, neighbors));

    EnforcerBlockerType old_type = tr->get_state();

    // If we got here, we are about to actually split the triangle.
    const double limit_squared = m_edge_limit_sqr;

    std::array<int, 3>& facet = tr->verts_idxs;
    std::array<const stl_vertex*, 3> pts = { &m_vertices[facet[0]].v,
                                             &m_vertices[facet[1]].v,
                                             &m_vertices[facet[2]].v};
    std::array<stl_vertex, 3> pts_transformed; // must stay in scope of pts !!!

    // In case the object is non-uniformly scaled, transform the
    // points to world coords.
     if (trafo != nullptr) {
        for (size_t i=0; i<pts.size(); ++i) {
            pts_transformed[i] = (*trafo) * (*pts[i]);
            pts[i] = &pts_transformed[i];
        }
     }

    std::array<double, 3> sides = {(*pts[2] - *pts[1]).squaredNorm(),
                                   (*pts[0] - *pts[2]).squaredNorm(),
                                   (*pts[1] - *pts[0]).squaredNorm()};

    boost::container::small_vector<int, 3> sides_to_split;
    int side_to_keep = -1;
    for (int pt_idx = 0; pt_idx<3; ++pt_idx) {
        if (sides[pt_idx] > limit_squared)
            sides_to_split.push_back(pt_idx);
        else
            side_to_keep = pt_idx;
    }
    if (sides_to_split.empty()) {
        // This shall be unselected.
        tr->set_division(0, 0);
        return;
    }

    // Save how the triangle will be split. Second argument makes sense only for one
    // or two split sides, otherwise the value is ignored.
    // A CPU edit handed off from GPU authority must keep new subdivisions in
    // the same midpoint four-child grammar. Keep the existing edge-length
    // stopping criterion and existing colored children; never approximate or
    // rebuild a previously painted partition to make it GPU-admissible.
    if (red_refinement)
        tr->set_division(3, 0);
    else
        tr->set_division(int(sides_to_split.size()),
            sides_to_split.size() == 2 ? side_to_keep : sides_to_split[0]);

    perform_split(facet_idx, neighbors, old_type);
}

// Is pointer in a triangle?
bool TriangleSelector::Cursor::is_pointer_in_triangle(const Triangle &tr, const std::vector<Vertex> &vertices) const {
    const Vec3f& p1 = vertices[tr.verts_idxs[0]].v;
    const Vec3f& p2 = vertices[tr.verts_idxs[1]].v;
    const Vec3f& p3 = vertices[tr.verts_idxs[2]].v;
    return this->is_pointer_in_triangle(p1, p2, p3);
}

// Determine whether this facet is potentially visible (still can be obscured).
bool TriangleSelector::Cursor::is_facet_visible(const Cursor &cursor, int facet_idx, const std::vector<Vec3f> &face_normals)
{
    assert(facet_idx < int(face_normals.size()));
    Vec3f n = face_normals[facet_idx];
    if (!cursor.uniform_scaling)
        n = cursor.trafo_normal * n;
    return n.dot(cursor.dir) < 0.f;
}

// How many vertices of a triangle are inside the circle?
int TriangleSelector::Cursor::vertices_inside(const Triangle &tr, const std::vector<Vertex> &vertices) const
{
    int inside = 0;
    for (size_t i = 0; i < 3; ++i)
        if (this->is_mesh_point_inside(vertices[tr.verts_idxs[i]].v))
            ++inside;

    return inside;
}

// Is any edge inside Sphere cursor?
bool TriangleSelector::Sphere::is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const
{
    std::array<Vec3f, 3> pts;
    for (int i = 0; i < 3; ++i) {
        pts[i] = vertices[tr.verts_idxs[i]].v;
        if (!this->uniform_scaling)
            pts[i] = this->trafo * pts[i];
    }

    for (int side = 0; side < 3; ++side) {
        const Vec3f &edge_a = pts[side];
        const Vec3f &edge_b = pts[side < 2 ? side + 1 : 0];
        if (test_line_inside_sphere(edge_a, edge_b, this->center, this->radius))
            return true;
    }
    return false;
}

// Is edge inside cursor?
bool TriangleSelector::Circle::is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const
{
    std::array<Vec3f, 3> pts;
    for (int i = 0; i < 3; ++i) {
        pts[i] = vertices[tr.verts_idxs[i]].v;
        if (!this->uniform_scaling)
            pts[i] = this->trafo * pts[i];
    }

    const Vec3f &p = this->center;
    for (int side = 0; side < 3; ++side) {
        const Vec3f &a      = pts[side];
        const Vec3f &b      = pts[side < 2 ? side + 1 : 0];
        Vec3f        s      = (b - a).normalized();
        float        t      = (p - a).dot(s);
        Vec3f        vector = a + t * s - p;

        // vector is 3D vector from center to the intersection. What we want to
        // measure is length of its projection onto plane perpendicular to dir.
        float dist_sqr = vector.squaredNorm() - std::pow(vector.dot(this->dir), 2.f);
        if (dist_sqr < this->radius_sqr && t >= 0.f && t <= (b - a).norm())
            return true;
    }
    return false;
}

TriangleSelector::HeightRange::HeightRange(float z_world_, const Vec3f &source_, float height_, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
    : SinglePointCursor(Vec3f(0.f, 0.f, 0.f), source_, 1.f, trafo_, clipping_plane_), m_z_world(z_world_), m_height(height_)
{
    uniform_scaling = false;//HeightRange must use world cs
    // overwrite base
    source       = trafo * source;
    radius       = height_;
    radius_sqr   = Slic3r::sqr(height_);
    trafo_normal = trafo.linear().inverse().transpose();
}

// BBS
bool TriangleSelector::HeightRange::is_pointer_in_triangle(const Vec3f& p1_, const Vec3f& p2_, const Vec3f& p3_) const
{
    return false;
}

bool TriangleSelector::HeightRange::is_mesh_point_inside(const Vec3f& point) const
{
    // just use 40% edge limit as tolerance
    const float tolerance = 0.02;
    const Vec3f transformed_point = trafo * point;
    float top_z = m_z_world + m_height + tolerance;
    float bot_z = m_z_world - tolerance;

    return transformed_point.z() > bot_z && transformed_point.z() < top_z;
}

bool TriangleSelector::HeightRange::is_edge_inside_cursor(const Triangle& tr, const std::vector<Vertex>& vertices) const
{
    float top_z = m_z_world + m_height + EPSILON;
    float bot_z = m_z_world - EPSILON;
    std::array<Vec3f, 3> pts;
    for (int i = 0; i < 3; ++i) {
        pts[i] = vertices[tr.verts_idxs[i]].v;
        pts[i] = this->trafo * pts[i];
    }

    return !((pts[0].z() < bot_z && pts[1].z() < bot_z && pts[2].z() < bot_z) ||
             (pts[0].z() > top_z && pts[1].z() > top_z && pts[2].z() > top_z));
}

// Recursively remove all subtriangles.
void TriangleSelector::undivide_triangle(int facet_idx)
{
    assert(facet_idx < int(m_triangles.size()));
    Triangle& tr = m_triangles[facet_idx];

    if (tr.is_split()) {
        ++m_fill_region_revision;
        ++m_fill_region_topology_revision;
        for (int i = 0; i <= tr.number_of_split_sides(); ++i) {
            int       child    = tr.children[i];
            Triangle &child_tr = m_triangles[child];
            assert(child_tr.valid());
            undivide_triangle(child);
            for (int j = 0; j < 3; ++j) {
                int     iv = child_tr.verts_idxs[j];
                Vertex &v  = m_vertices[iv];
                assert(v.ref_cnt > 0);
                if (-- v.ref_cnt == 0) {
                    // Release this vertex.
                    // Chain released vertices into a linked list through ref_cnt.
                    assert(m_free_vertices_head >= -1 && m_free_vertices_head < int(m_vertices.size()));
                    memcpy(&m_vertices[iv].v[0], &m_free_vertices_head, sizeof(m_free_vertices_head));
                    m_free_vertices_head = iv;
                    assert(m_free_vertices_head >= -1 && m_free_vertices_head < int(m_vertices.size()));
                }
            }
            // Chain released triangles into a linked list through children[0].
            assert(child_tr.valid());
            child_tr.m_valid = false;
            assert(m_free_triangles_head >= -1 && m_free_triangles_head < int(m_triangles.size()));
            assert(m_free_triangles_head == -1 || ! m_triangles[m_free_triangles_head].valid());
            child_tr.children[0] = m_free_triangles_head;
            m_free_triangles_head = child;
            assert(m_free_triangles_head >= -1 && m_free_triangles_head < int(m_triangles.size()));
            ++m_invalid_triangles;
        }
        tr.set_division(0, 0); // not split
    }
}

void TriangleSelector::remove_useless_children(int facet_idx)
{
    // Check that all children are leafs of the same type. If not, try to
    // make them (recursive call). Remove them if sucessful.

    assert(facet_idx < int(m_triangles.size()) && m_triangles[facet_idx].valid());
    Triangle& tr = m_triangles[facet_idx];

    if (! tr.is_split()) {
        // This is a leaf, there nothing to do. This can happen during the
        // first (non-recursive call). Shouldn't otherwise.
        return;
    }

    // Call this for all non-leaf children.
    for (int child_idx=0; child_idx<=tr.number_of_split_sides(); ++child_idx) {
        assert(child_idx < int(m_triangles.size()) && m_triangles[child_idx].valid());
        if (m_triangles[tr.children[child_idx]].is_split())
            remove_useless_children(tr.children[child_idx]);
    }


    // Return if a child is not leaf or two children differ in type.
    EnforcerBlockerType first_child_type = EnforcerBlockerType::NONE;
    for (int child_idx=0; child_idx<=tr.number_of_split_sides(); ++child_idx) {
        if (m_triangles[tr.children[child_idx]].is_split())
            return;
        if (child_idx == 0)
            first_child_type = m_triangles[tr.children[0]].get_state();
        else if (m_triangles[tr.children[child_idx]].get_state() != first_child_type)
            return;
    }

    // If we got here, the children can be removed.
    undivide_triangle(facet_idx);
    tr.set_state(first_child_type);
}

void TriangleSelector::garbage_collect()
{
    ensure_state_materialized();
    ++m_fill_region_revision;
    ++m_fill_region_topology_revision;
    // First make a map from old to new triangle indices.
    int new_idx = m_orig_size_indices;
    std::vector<int> new_triangle_indices(m_triangles.size(), -1);
    for (int i = m_orig_size_indices; i<int(m_triangles.size()); ++i)
        if (m_triangles[i].valid())
            new_triangle_indices[i] = new_idx ++;

    // Now we know which vertices are not referenced anymore. Make a map
    // from old idxs to new ones, like we did for triangles.
    new_idx = m_orig_size_vertices;
    std::vector<int> new_vertices_indices(m_vertices.size(), -1);
    for (int i=m_orig_size_vertices; i<int(m_vertices.size()); ++i) {
        assert(m_vertices[i].ref_cnt >= 0);
        if (m_vertices[i].ref_cnt != 0)
            new_vertices_indices[i] = new_idx ++;
    }

    // We can remove all invalid triangles and vertices that are no longer referenced.
    m_triangles.erase(std::remove_if(m_triangles.begin()+m_orig_size_indices, m_triangles.end(),
                          [](const Triangle& tr) { return ! tr.valid(); }),
                      m_triangles.end());
    m_vertices.erase(std::remove_if(m_vertices.begin()+m_orig_size_vertices, m_vertices.end(),
                          [](const Vertex& vert) { return vert.ref_cnt == 0; }),
                      m_vertices.end());

    // Now go through all remaining triangles and update changed indices.
    for (Triangle& tr : m_triangles) {
        assert(tr.valid());

        if (tr.is_split()) {
            // There are children. Update their indices.
            for (int j=0; j<=tr.number_of_split_sides(); ++j) {
                assert(new_triangle_indices[tr.children[j]] != -1);
                tr.children[j] = new_triangle_indices[tr.children[j]];
            }
        }

        // Update indices into m_vertices. The original vertices are never
        // touched and need not be reindexed.
        for (int& idx : tr.verts_idxs) {
            if (idx >= m_orig_size_vertices) {
                assert(new_vertices_indices[idx] != -1);
                idx = new_vertices_indices[idx];
            }
        }
    }

    m_invalid_triangles = 0;
    m_free_triangles_head = -1;
    m_free_vertices_head = -1;
}

TriangleSelector::TriangleSelector(const TriangleMesh& mesh, float edge_limit,
    SourceGeometryMode source_geometry)
    : TriangleSelector(mesh,
        std::make_shared<const std::vector<Vec3i32>>(its_face_neighbors(mesh.its)),
        std::make_shared<const std::vector<Vec3f>>(its_face_normals(mesh.its)),
        edge_limit, ImmutableGeometryTag{})
{
    m_source_geometry_deferred = source_geometry == SourceGeometryMode::DeferredGpuEntry;
    reset();
}

TriangleSelector::TriangleSelector(const TriangleMesh& mesh,
    std::shared_ptr<const std::vector<Vec3i32>> neighbors,
    std::shared_ptr<const std::vector<Vec3f>> normals,
    float edge_limit, ImmutableGeometryTag)
    : m_mesh{mesh}, m_neighbors_owner(std::move(neighbors)),
      m_face_normals_owner(std::move(normals)), m_neighbors(*m_neighbors_owner),
      m_face_normals(*m_face_normals_owner), m_edge_limit(edge_limit),
      m_invalid_triangles(0), m_orig_size_vertices(int(mesh.its.vertices.size())),
      m_orig_size_indices(int(mesh.its.indices.size()))
{
    assert(m_neighbors.size() == mesh.its.indices.size());
    assert(m_face_normals.size() == mesh.its.indices.size());
}

TriangleSelector::TriangleSelector(const TriangleSelector& source,
    SourceGeometryMode source_geometry, ImmutableGeometryTag)
    : TriangleSelector(source.m_mesh, source.m_neighbors_owner, source.m_face_normals_owner,
        source.m_edge_limit, ImmutableGeometryTag{})
{
    m_source_geometry_deferred = source_geometry == SourceGeometryMode::DeferredGpuEntry;
    reset();
}

std::unique_ptr<TriangleSelector> TriangleSelector::make_isolated_geometry_selector() const
{
    // Return the concrete base type: TriangleSelector has no virtual destructor.
    // Mutable geometry is populated later by the isolated worker, not here.
    return std::unique_ptr<TriangleSelector>(new TriangleSelector(m_mesh,
        m_neighbors_owner, m_face_normals_owner, m_edge_limit, ImmutableGeometryTag{}));
}

std::unique_ptr<TriangleSelector> TriangleSelector::make_isolated_geometry_selector(const TriangleSelector& source)
{
    return source.make_isolated_geometry_selector();
}

void TriangleSelector::reserve_isolated_geometry_storage(TriangleSelector& selector,
    size_t triangles, size_t vertices)
{
    // The worker has already counted the exact split descriptors. Reserve once
    // before reset/deserialization to avoid geometric growth of large arrays.
    assert(selector.m_triangles.empty() && selector.m_vertices.empty());
    selector.m_triangles.reserve(triangles);
    selector.m_vertices.reserve(vertices);
}

std::unique_ptr<TriangleSelector> TriangleSelector::make_isolated_state_only_selector() const
{
    if (m_deferred_data || m_source_geometry_deferred) return {};
    auto snapshot = make_isolated_geometry_selector();
    snapshot->m_state_only_snapshot_source = this;
    snapshot->m_fill_region_revision = m_fill_region_revision;
    snapshot->m_fill_region_topology_revision = m_fill_region_topology_revision;
    snapshot->m_pending_changed_source_facets_revision = m_pending_changed_source_facets_revision;
    snapshot->m_seed_fill_selection_revision = m_seed_fill_selection_revision;
    snapshot->m_invalid_triangles = m_invalid_triangles;
    reserve_isolated_geometry_storage(*snapshot, m_triangles.size(), m_vertices.size());
    snapshot->m_pending_paint_changed_source_facets.reserve(m_pending_paint_changed_source_facets.size());
    snapshot->m_pending_render_changed_source_facets.reserve(m_pending_render_changed_source_facets.size());
    snapshot->m_pending_paint_changed_source_facet_mask.reserve(m_pending_paint_changed_source_facet_mask.size());
    snapshot->m_pending_render_changed_source_facet_mask.reserve(m_pending_render_changed_source_facet_mask.size());
    return snapshot;
}

bool TriangleSelector::isolated_state_only_snapshot_current(const TriangleSelector& snapshot) const noexcept
{
    return snapshot.m_state_only_snapshot_source == this && &snapshot.m_mesh == &m_mesh &&
        !m_deferred_data && !m_source_geometry_deferred && snapshot.m_fill_region_revision == m_fill_region_revision &&
        snapshot.m_fill_region_topology_revision == m_fill_region_topology_revision &&
        snapshot.m_pending_changed_source_facets_revision == m_pending_changed_source_facets_revision &&
        snapshot.m_seed_fill_selection_revision == m_seed_fill_selection_revision;
}

uint64_t TriangleSelector::isolated_state_only_storage_bytes(const TriangleSelector& snapshot) noexcept
{
    return uint64_t(snapshot.m_triangles.capacity()) * sizeof(Triangle) +
        uint64_t(snapshot.m_vertices.capacity()) * sizeof(Vertex) +
        uint64_t(snapshot.m_pending_paint_changed_source_facets.capacity()) * sizeof(int) +
        uint64_t(snapshot.m_pending_render_changed_source_facets.capacity()) * sizeof(int) +
        uint64_t(snapshot.m_pending_paint_changed_source_facet_mask.capacity()) +
        uint64_t(snapshot.m_pending_render_changed_source_facet_mask.capacity());
}

bool TriangleSelector::copy_isolated_state_only_snapshot_step(TriangleSelector& snapshot,
    size_t byte_budget, bool& complete) const
{
    complete = false;
    if (!isolated_state_only_snapshot_current(snapshot) || byte_budget == 0u) return false;
    auto copy = [byte_budget](const auto& source, auto& target) {
        if (target.size() == source.size()) return false;
        const size_t count = std::min(source.size() - target.size(),
            std::max(size_t(1), byte_budget / sizeof(typename std::decay_t<decltype(target)>::value_type)));
        target.insert(target.end(), source.begin() + target.size(), source.begin() + target.size() + count);
        return true;
    };
    // Each invocation copies at most one bounded block. Every block rechecks
    // the original owner and all mutable generations before reading live data.
    if (!copy(m_triangles, snapshot.m_triangles) && !copy(m_vertices, snapshot.m_vertices) &&
        !copy(m_pending_paint_changed_source_facets, snapshot.m_pending_paint_changed_source_facets) &&
        !copy(m_pending_render_changed_source_facets, snapshot.m_pending_render_changed_source_facets) &&
        !copy(m_pending_paint_changed_source_facet_mask, snapshot.m_pending_paint_changed_source_facet_mask))
        copy(m_pending_render_changed_source_facet_mask, snapshot.m_pending_render_changed_source_facet_mask);
    complete = snapshot.m_triangles.size() == m_triangles.size() && snapshot.m_vertices.size() == m_vertices.size() &&
        snapshot.m_pending_paint_changed_source_facets.size() == m_pending_paint_changed_source_facets.size() &&
        snapshot.m_pending_render_changed_source_facets.size() == m_pending_render_changed_source_facets.size();
    complete = complete &&
        snapshot.m_pending_paint_changed_source_facet_mask.size() == m_pending_paint_changed_source_facet_mask.size() &&
        snapshot.m_pending_render_changed_source_facet_mask.size() == m_pending_render_changed_source_facet_mask.size();
    snapshot.m_state_only_snapshot_complete = complete;
    return true;
}

void TriangleSelector::reset()
{
    TriangleSelectorPreparationScope::checkpoint(TriangleSelectorPreparationScope::Phase::Geometry);
    m_deferred_data.reset();
    m_state_only_snapshot_source = nullptr;
    m_state_only_snapshot_complete = false;
    ++m_fill_region_revision;
    ++m_fill_region_topology_revision;
    const uint64_t reset_revision = m_fill_region_revision;
    const uint64_t reset_topology_revision = m_fill_region_topology_revision;
    m_vertices.clear();
    m_triangles.clear();
    m_invalid_triangles = 0;
    m_free_triangles_head = -1;
    m_free_vertices_head = -1;
    if (m_source_geometry_deferred) {
        // Logical clear/validated deferred replacement must not recreate the
        // source-sized arrays. Keep immutable source counts for exact identity.
        assert(m_vertices.capacity() == 0u && m_triangles.capacity() == 0u);
        m_orig_size_vertices = int(m_mesh.its.vertices.size());
        m_orig_size_indices = int(m_mesh.its.indices.size());
        return;
    }
    m_vertices.reserve(m_mesh.its.vertices.size());
    for (const stl_vertex& vert : m_mesh.its.vertices) {
        TriangleSelectorPreparationScope::checkpoint(TriangleSelectorPreparationScope::Phase::Geometry);
        m_vertices.emplace_back(vert);
    }
    m_triangles.reserve(m_mesh.its.indices.size());
    for (size_t i = 0; i < m_mesh.its.indices.size(); ++i) {
        TriangleSelectorPreparationScope::checkpoint(TriangleSelectorPreparationScope::Phase::Geometry);
        const stl_triangle_vertex_indices &ind = m_mesh.its.indices[i];
        push_triangle(ind[0], ind[1], ind[2], int(i));
    }
    m_orig_size_vertices = int(m_vertices.size());
    m_orig_size_indices  = int(m_triangles.size());
    m_fill_region_revision = reset_revision;
    m_fill_region_topology_revision = reset_topology_revision;
}

void TriangleSelector::set_edge_limit(float edge_limit)
{
    m_edge_limit_sqr = std::pow(edge_limit, 2.f);
}

int TriangleSelector::push_triangle(int a, int b, int c, int source_triangle, const EnforcerBlockerType state)
{
    ++m_fill_region_revision;
    ++m_fill_region_topology_revision;
    for (int i : {a, b, c}) {
        assert(i >= 0 && i < int(m_vertices.size()));
        ++m_vertices[i].ref_cnt;
    }
    int idx;
    if (m_free_triangles_head == -1) {
        // Allocate a new triangle.
        assert(m_invalid_triangles == 0);
        idx = int(m_triangles.size());
        m_triangles.emplace_back(a, b, c, source_triangle, state);
    } else {
        // Reuse triangle from the free list.
        assert(m_free_triangles_head >= -1 && m_free_triangles_head < int(m_triangles.size()));
        assert(! m_triangles[m_free_triangles_head].valid());
        assert(m_invalid_triangles > 0);
        idx = m_free_triangles_head;
        m_free_triangles_head = m_triangles[idx].children[0];
        -- m_invalid_triangles;
        assert(m_free_triangles_head >= -1 && m_free_triangles_head < int(m_triangles.size()));
        assert(m_free_triangles_head == -1 || ! m_triangles[m_free_triangles_head].valid());
        assert(m_invalid_triangles >= 0);
        assert((m_invalid_triangles == 0) == (m_free_triangles_head == -1));
        m_triangles[idx] = {a, b, c, source_triangle, state};
    }
    assert(m_triangles[idx].valid());
    return idx;
}

// called by deserialize() and select_patch()->select_triangle()->...select_triangle()->split_triangle()
// Split a triangle based on Triangle::number_of_split_sides() and Triangle::special_side()
// by allocating child triangles and midpoint vertices.
// Midpoint vertices are possibly reused by traversing children of neighbor triangles.
void TriangleSelector::perform_split(int facet_idx, const Vec3i32 &neighbors, EnforcerBlockerType old_state)
{
    // The caller already changed the parent's split descriptor. Invalidate
    // before reserve/midpoint allocation, which may fail before push_triangle().
    ++m_fill_region_revision;
    ++m_fill_region_topology_revision;
    // Reserve space for the new triangles upfront, so that the reference to this triangle will not change.
    {
        size_t num_triangles_new = m_triangles.size() + m_triangles[facet_idx].number_of_split_sides() + 1;
        if (m_triangles.capacity() < num_triangles_new)
            m_triangles.reserve(next_highest_power_of_2(num_triangles_new));
    }

    Triangle &tr = m_triangles[facet_idx];
    assert(tr.is_split());

    // indices of triangle vertices
#ifdef NDEBUG
    boost::container::small_vector<int, 6> verts_idxs;
#else // NDEBUG
    // For easier debugging.
    std::vector<int> verts_idxs;
    verts_idxs.reserve(6);
#endif // NDEBUG
    for (int j=0, idx = tr.special_side(); j<3; ++j, idx = next_idx_modulo(idx, 3))
        verts_idxs.push_back(tr.verts_idxs[idx]);

    auto get_alloc_vertex = [this, &neighbors, &verts_idxs](int edge, int i1, int i2) -> int {
        return this->triangle_midpoint_or_allocate(neighbors(edge), verts_idxs[i1], verts_idxs[i2]);
    };

    int ichild = 0;
    switch (tr.number_of_split_sides()) {
    case 1:
        verts_idxs.insert(verts_idxs.begin()+2, get_alloc_vertex(next_idx_modulo(tr.special_side(), 3), 2, 1));
        tr.children[ichild ++] = push_triangle(verts_idxs[0], verts_idxs[1], verts_idxs[2], tr.source_triangle, old_state);
        tr.children[ichild   ] = push_triangle(verts_idxs[2], verts_idxs[3], verts_idxs[0], tr.source_triangle, old_state);
        break;

    case 2:
        verts_idxs.insert(verts_idxs.begin()+1, get_alloc_vertex(tr.special_side(), 1, 0));
        verts_idxs.insert(verts_idxs.begin()+4, get_alloc_vertex(prev_idx_modulo(tr.special_side(), 3), 0, 3));
        tr.children[ichild ++] = push_triangle(verts_idxs[0], verts_idxs[1], verts_idxs[4], tr.source_triangle, old_state);
        tr.children[ichild ++] = push_triangle(verts_idxs[1], verts_idxs[2], verts_idxs[4], tr.source_triangle, old_state);
        tr.children[ichild   ] = push_triangle(verts_idxs[2], verts_idxs[3], verts_idxs[4], tr.source_triangle, old_state);
        break;

    case 3:
        assert(tr.special_side() == 0);
        verts_idxs.insert(verts_idxs.begin()+1, get_alloc_vertex(0, 1, 0));
        verts_idxs.insert(verts_idxs.begin()+3, get_alloc_vertex(1, 3, 2));
        verts_idxs.insert(verts_idxs.begin()+5, get_alloc_vertex(2, 0, 4));
        tr.children[ichild ++] = push_triangle(verts_idxs[0], verts_idxs[1], verts_idxs[5], tr.source_triangle, old_state);
        tr.children[ichild ++] = push_triangle(verts_idxs[1], verts_idxs[2], verts_idxs[3], tr.source_triangle, old_state);
        tr.children[ichild ++] = push_triangle(verts_idxs[3], verts_idxs[4], verts_idxs[5], tr.source_triangle, old_state);
        tr.children[ichild   ] = push_triangle(verts_idxs[1], verts_idxs[3], verts_idxs[5], tr.source_triangle, old_state);
        break;

    default:
        break;
    }

#ifndef NDEBUG
    assert(this->verify_triangle_neighbors(tr, neighbors));
    for (int i = 0; i <= tr.number_of_split_sides(); ++i) {
        Vec3i32 n = this->child_neighbors(tr, neighbors, i);
        assert(this->verify_triangle_neighbors(m_triangles[tr.children[i]], n));
    }
#endif // NDEBUG
}

bool TriangleSelector::has_facets(EnforcerBlockerType state) const
{
    ensure_state_materialized();
    for (const Triangle& tr : m_triangles)
        if (tr.valid() && ! tr.is_split() && tr.get_state() == state)
            return true;
    return false;
}

int TriangleSelector::num_facets(EnforcerBlockerType state) const
{
    ensure_state_materialized();
    int cnt = 0;
    for (const Triangle& tr : m_triangles)
        if (tr.valid() && ! tr.is_split() && tr.get_state() == state)
            ++ cnt;
    return cnt;
}

indexed_triangle_set TriangleSelector::get_facets(EnforcerBlockerType state) const
{
    ensure_state_materialized();
    indexed_triangle_set out;
    std::vector<int> vertex_map(m_vertices.size(), -1);
    for (const Triangle& tr : m_triangles) {
        if (tr.valid() && ! tr.is_split() && tr.get_state() == state) {
            stl_triangle_vertex_indices indices;
            for (int i=0; i<3; ++i) {
                int j = tr.verts_idxs[i];
                if (vertex_map[j] == -1) {
                    vertex_map[j] = int(out.vertices.size());
                    out.vertices.emplace_back(m_vertices[j].v);
                }
                indices[i] = vertex_map[j];
            }
            out.indices.emplace_back(indices);
        }
    }
    return out;
}

// BBS
void TriangleSelector::get_facets(std::vector<indexed_triangle_set>& facets_per_type) const
{
    ensure_state_materialized();
    facets_per_type.clear();

    for (int type = (int)EnforcerBlockerType::NONE; type <= (int)EnforcerBlockerType::ExtruderMax; type++) {
        facets_per_type.emplace_back();
        indexed_triangle_set& its = facets_per_type.back();
        std::vector<int> vertex_map(m_vertices.size(), -1);

        for (const Triangle& tr : m_triangles) {
            if (tr.valid() && !tr.is_split() && tr.get_state() == (EnforcerBlockerType)type) {
                stl_triangle_vertex_indices indices;
                for (int i = 0; i < 3; ++i) {
                    int j = tr.verts_idxs[i];
                    if (vertex_map[j] == -1) {
                        vertex_map[j] = int(its.vertices.size());
                        its.vertices.emplace_back(m_vertices[j].v);
                    }
                    indices[i] = vertex_map[j];
                }
                its.indices.emplace_back(indices);
            }
        }
    }
}

indexed_triangle_set TriangleSelector::get_facets_strict(EnforcerBlockerType state) const
{
    ensure_state_materialized();
    indexed_triangle_set out;

    size_t num_vertices = 0;
    for (const Vertex &v : m_vertices)
        if (v.ref_cnt > 0)
            ++ num_vertices;
    out.vertices.reserve(num_vertices);
    std::vector<int> vertex_map(m_vertices.size(), -1);
    for (size_t i = 0; i < m_vertices.size(); ++ i)
        if (const Vertex &v = m_vertices[i]; v.ref_cnt > 0) {
            vertex_map[i] = int(out.vertices.size());
            out.vertices.emplace_back(v.v);
        }

    for (int itriangle = 0; itriangle < m_orig_size_indices; ++ itriangle)
        this->get_facets_strict_recursive(m_triangles[itriangle], m_neighbors[itriangle], state, out.indices);

    for (auto &triangle : out.indices)
        for (int i = 0; i < 3; ++ i)
            triangle(i) = vertex_map[triangle(i)];

    return out;
}

void TriangleSelector::get_facets_strict_recursive(
    const Triangle                              &tr,
    const Vec3i32                                 &neighbors,
    EnforcerBlockerType                          state,
    std::vector<stl_triangle_vertex_indices>    &out_triangles) const
{
    if (tr.is_split()) {
        for (int i = 0; i <= tr.number_of_split_sides(); ++ i)
            this->get_facets_strict_recursive(
                m_triangles[tr.children[i]],
                this->child_neighbors(tr, neighbors, i),
                state, out_triangles);
    } else if (tr.get_state() == state)
        this->get_facets_split_by_tjoints({tr.verts_idxs[0], tr.verts_idxs[1], tr.verts_idxs[2]}, neighbors, out_triangles);
}

void TriangleSelector::get_facets_split_by_tjoints(const Vec3i32 &vertices, const Vec3i32 &neighbors, std::vector<stl_triangle_vertex_indices> &out_triangles) const
{
// Export this triangle, but first collect the T-joint vertices along its edges.
    Vec3i32 midpoints(
        this->triangle_midpoint(neighbors(0), vertices(1), vertices(0)),
        this->triangle_midpoint(neighbors(1), vertices(2), vertices(1)),
        this->triangle_midpoint(neighbors(2), vertices(0), vertices(2)));
    int splits = (midpoints(0) != -1) + (midpoints(1) != -1) + (midpoints(2) != -1);
    switch (splits) {
    case 0:
        // Just emit this triangle.
        out_triangles.emplace_back(vertices(0), vertices(1), vertices(2));
        break;
    case 1:
    {
        // Split to two triangles
        int i = midpoints(0) != -1 ? 2 : midpoints(1) != -1 ? 0 : 1;
        int j = next_idx_modulo(i, 3);
        int k = next_idx_modulo(j, 3);
        this->get_facets_split_by_tjoints(
            { vertices(i), vertices(j), midpoints(j) },
            { neighbors(i),
              this->neighbor_child(neighbors(j), vertices(k), vertices(j), Partition::Second),
              -1 },
              out_triangles);
        this->get_facets_split_by_tjoints(
            { midpoints(j), vertices(k), vertices(i) },
            { this->neighbor_child(neighbors(j), vertices(k), vertices(j), Partition::First),
              neighbors(k),
              -1 },
              out_triangles);
        break;
    }
    case 2:
    {
        // Split to three triangles.
        int i = midpoints(0) == -1 ? 2 : midpoints(1) == -1 ? 0 : 1;
        int j = next_idx_modulo(i, 3);
        int k = next_idx_modulo(j, 3);
        this->get_facets_split_by_tjoints(
            { vertices(i), midpoints(i), midpoints(k) },
            { this->neighbor_child(neighbors(i), vertices(j), vertices(i), Partition::Second),
              -1,
              this->neighbor_child(neighbors(k), vertices(i), vertices(k), Partition::First) },
              out_triangles);
        this->get_facets_split_by_tjoints(
            { midpoints(i), vertices(j), midpoints(k) },
            { this->neighbor_child(neighbors(i), vertices(j), vertices(i), Partition::First),
              -1, -1 },
              out_triangles);
        this->get_facets_split_by_tjoints(
            { vertices(j), vertices(k), midpoints(k) },
            { neighbors(j),
              this->neighbor_child(neighbors(k), vertices(i), vertices(k), Partition::Second),
              -1 },
              out_triangles);
        break;
    }
    default:
        assert(splits == 3);
        // Split to 4 triangles.
        this->get_facets_split_by_tjoints(
            { vertices(0), midpoints(0), midpoints(2) },
            { this->neighbor_child(neighbors(0), vertices(1), vertices(0), Partition::Second),
              -1, 
              this->neighbor_child(neighbors(2), vertices(0), vertices(2), Partition::First) },
              out_triangles);
        this->get_facets_split_by_tjoints(
            { midpoints(0), vertices(1), midpoints(1) },
            { this->neighbor_child(neighbors(0), vertices(1), vertices(0), Partition::First),
              this->neighbor_child(neighbors(1), vertices(2), vertices(1), Partition::Second),
              -1 },
              out_triangles);
        this->get_facets_split_by_tjoints(
            { midpoints(1), vertices(2), midpoints(2) },
            { this->neighbor_child(neighbors(1), vertices(2), vertices(1), Partition::First),
              this->neighbor_child(neighbors(2), vertices(0), vertices(2), Partition::Second),
              -1 },
              out_triangles);
        out_triangles.emplace_back(midpoints);
        break;
    }
}

std::vector<Vec2i32> TriangleSelector::get_seed_fill_contour() const {
    if (m_deferred_data || m_source_geometry_deferred)
        return {};
    std::vector<Vec2i32> edges_out;
    for (int facet_idx = 0; facet_idx < this->m_orig_size_indices; ++facet_idx) {
        const Vec3i32 neighbors = m_neighbors[facet_idx];
        assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));
        this->get_seed_fill_contour_recursive(facet_idx, neighbors, neighbors, edges_out);
    }

    return edges_out;
}

void TriangleSelector::get_seed_fill_contour_for_facet(int facet_idx, std::vector<Vec2i32> &edges_out) const
{
    if (m_deferred_data || m_source_geometry_deferred)
        return;
    if (facet_idx < 0 || facet_idx >= this->m_orig_size_indices)
        return;

    const Vec3i32 neighbors = m_neighbors[facet_idx];
    assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));
    this->get_seed_fill_contour_recursive(facet_idx, neighbors, neighbors, edges_out);
}

void TriangleSelector::get_leaf_triangles_for_source_facet(int facet_idx, std::vector<int> &out_leaf_triangles) const
{
    ensure_state_materialized();
    out_leaf_triangles.clear();
    if (facet_idx < 0 || facet_idx >= this->m_orig_size_indices)
        return;

    collect_leaf_triangles_recursive(facet_idx, out_leaf_triangles);
}
void TriangleSelector::collect_leaf_triangles_recursive(int facet_idx, std::vector<int> &out_leaf_triangles) const
{
    assert(facet_idx != -1 && facet_idx < int(m_triangles.size()));

    const Triangle *tr = &m_triangles[facet_idx];
    if (!tr->valid())
        return;

    if (tr->is_split()) {
        const int num_of_children = tr->number_of_split_sides() + 1;
        if (num_of_children != 1) {
            for (int child_idx = 0; child_idx < num_of_children; ++child_idx) {
                assert(child_idx < int(tr->children.size()));
                assert(tr->children[child_idx] < int(m_triangles.size()));
                collect_leaf_triangles_recursive(tr->children[child_idx], out_leaf_triangles);
            }
        }
    } else {
        out_leaf_triangles.emplace_back(facet_idx);
    }
}
void TriangleSelector::get_seed_fill_contour_recursive(const int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated, std::vector<Vec2i32> &edges_out) const {
    assert(facet_idx != -1 && facet_idx < int(m_triangles.size()));
    assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));
    const Triangle *tr = &m_triangles[facet_idx];
    if (!tr->valid())
        return;

    if (tr->is_split()) {
        int num_of_children = tr->number_of_split_sides() + 1;
        if (num_of_children != 1) {
            for (int i = 0; i < num_of_children; ++i) {
                assert(i < int(tr->children.size()));
                assert(tr->children[i] < int(m_triangles.size()));
                // Recursion, deep first search over the children of this triangle.
                // All children of this triangle were created by splitting a single source triangle of the original mesh.
                const Vec3i32 child_neighbors = this->child_neighbors(*tr, neighbors, i);
                this->get_seed_fill_contour_recursive(tr->children[i], child_neighbors,
                                                      this->child_neighbors_propagated(*tr, neighbors_propagated, i, child_neighbors), edges_out);
            }
        }
    } else if (tr->is_selected_by_seed_fill()) {
        Vec3i32 vertices = {m_triangles[facet_idx].verts_idxs[0], m_triangles[facet_idx].verts_idxs[1], m_triangles[facet_idx].verts_idxs[2]};
        append_touching_edges(neighbors(0), vertices(1), vertices(0), edges_out);
        append_touching_edges(neighbors(1), vertices(2), vertices(1), edges_out);
        append_touching_edges(neighbors(2), vertices(0), vertices(2), edges_out);

        // It appends the edges that are touching the triangle only by part of the edge that means the triangles are from lower depth.
        for (int idx = 0; idx < 3; ++idx)
            if (int neighbor_tr_idx = neighbors_propagated(idx); neighbor_tr_idx != -1 && !m_triangles[neighbor_tr_idx].is_split() && !m_triangles[neighbor_tr_idx].is_selected_by_seed_fill())
                edges_out.emplace_back(vertices(idx), vertices(next_idx_modulo(idx, 3)));
    }
}

TriangleSelector::TriangleSplittingData TriangleSelector::serialize() const {
    if (m_deferred_data)
        return *m_deferred_data;
    // An opted-in source without a retained payload is the canonical clear
    // value, not a missing/partially decoded painted tree.
    if (m_source_geometry_deferred)
        return {};
    // Each original triangle of the mesh is assigned a number encoding its state
    // or how it is split. Each triangle is encoded by 4 bits (xxyy) or 8 bits (zzzzxxyy):
    // leaf triangle: xx = EnforcerBlockerType (Only values 0, 1, and 2. Value 3 is used as an indicator for additional 4 bits.), yy = 0
    // leaf triangle: xx = 0b11, yy = 0b00, zzzz = EnforcerBlockerType (subtracted by 3)
    // non-leaf:      xx = special side, yy = number of split sides
    // These are bitwise appended and formed into one 64-bit integer.

    // The function returns a map from original triangle indices to
    // stream of bits encoding state and offsprings.

    // Using an explicit function object to support recursive call of Serializer::serialize().
    // This is cheaper than the previous implementation using a recursive call of type erased std::function.
    // (std::function calls using a pointer, while this implementation calls directly).
    struct Serializer {
        const TriangleSelector* triangle_selector;
        TriangleSplittingData data;

        void serialize(int facet_idx) {
            TriangleSelectorPreparationScope::checkpoint(TriangleSelectorPreparationScope::Phase::Verification);
            const Triangle& tr = triangle_selector->m_triangles[facet_idx];

            // Always save number of split sides. It is zero for unsplit triangles.
            int split_sides = tr.number_of_split_sides();
            assert(split_sides >= 0 && split_sides <= 3);

            data.bitstream.push_back(split_sides & 0b01);
            data.bitstream.push_back(split_sides & 0b10);

            if (split_sides) {
                // If this triangle is split, save which side is split (in case
                // of one split) or kept (in case of two splits). The value will
                // be ignored for 3-side split.
                assert(tr.is_split() && split_sides > 0);
                assert(tr.special_side() >= 0 && tr.special_side() <= 3);
                data.bitstream.push_back(tr.special_side() & 0b01);
                data.bitstream.push_back(tr.special_side() & 0b10);
                // Now save all children.
                // Serialized in reverse order for compatibility with PrusaSlicer 2.3.1.
                for (int child_idx = split_sides; child_idx >= 0; -- child_idx)
                    this->serialize(tr.children[child_idx]);
            } else {
                // In case this is leaf, we better save information about its state.
                int n = int(tr.get_state());
                if (n <= static_cast<size_t>(EnforcerBlockerType::ExtruderMax))
                    data.used_states[n] = true;

                if (n >= 3) {
                    // Store "11" plus one or more 4-bit chunks of (n - 3), where
                    // 0b1111 indicates that another chunk follows.
                    data.bitstream.insert(data.bitstream.end(), { true, true });
                    n -= 3;
                    while (n >= 15) {
                        for (size_t bit_idx = 0; bit_idx < 4; ++bit_idx)
                            data.bitstream.push_back(uint64_t(0b1111) & (uint64_t(0b0001) << bit_idx));
                        n -= 15;
                    }
                    for (size_t bit_idx = 0; bit_idx < 4; ++bit_idx)
                        data.bitstream.push_back(n & (uint64_t(0b0001) << bit_idx));
                } else {
                    // Simple case, compatible with PrusaSlicer 2.3.1 and older for storing paint on supports and seams.
                    // Store 2 bits of n.
                    data.bitstream.push_back(n & 0b01);
                    data.bitstream.push_back(n & 0b10);
                }
            }
        }
    } out { this };

    out.data.triangles_to_split.reserve(m_orig_size_indices);
    for (int i=0; i<m_orig_size_indices; ++i) {
        TriangleSelectorPreparationScope::checkpoint(TriangleSelectorPreparationScope::Phase::Verification);
        if (const Triangle& tr = m_triangles[i]; tr.is_split() || tr.get_state() != EnforcerBlockerType::NONE) {
            // Store index of the first bit assigned to ith triangle.
            out.data.triangles_to_split.emplace_back(i, int(out.data.bitstream.size()));
            // out the triangle bits.
            out.serialize(i);
        }
    }

    // May be stored onto Undo / Redo stack, thus conserve memory.
    out.data.triangles_to_split.shrink_to_fit();
    out.data.bitstream.shrink_to_fit();
    return out.data;
}

bool TriangleSelector::defer_deserialize(const TriangleSplittingData& data, EnforcerBlockerType max_ebt)
{
    // Only canonical streams can be returned verbatim by serialize(). Check
    // every code, mapping and used-state flag without building vertices/nodes.
    if (int(max_ebt) < 0 || max_ebt > EnforcerBlockerType::ExtruderMax ||
        data.triangles_to_split.empty() || data.bitstream.size() % 4u != 0u)
        return false;
    std::vector<bool> used(size_t(EnforcerBlockerType::ExtruderMax) + 1u, false);
    size_t cursor = 0u;
    int previous_root = -1;
    auto nibble = [&](unsigned& value) {
        TriangleSelectorPreparationScope::checkpoint(TriangleSelectorPreparationScope::Phase::Validation);
        if (data.bitstream.size() - cursor < 4u) return false;
        value = 0u;
        for (unsigned bit = 0u; bit < 4u; ++bit)
            value |= unsigned(data.bitstream[cursor++]) << bit;
        return true;
    };
    for (const auto& mapping : data.triangles_to_split) {
        if (mapping.triangle_idx <= previous_root || mapping.triangle_idx < 0 ||
            size_t(mapping.triangle_idx) >= m_mesh.its.indices.size() ||
            mapping.bitstream_start_idx < 0 || size_t(mapping.bitstream_start_idx) != cursor)
            return false;
        previous_root = mapping.triangle_idx;
        size_t remaining = 1u;
        bool root = true;
        while (remaining != 0u) {
            unsigned code = 0u;
            if (!nibble(code)) return false;
            --remaining;
            const unsigned splits = code & 3u;
            if (splits != 0u) {
                if ((splits == 3u && (code >> 2u) != 0u) ||
                    (splits != 3u && (code >> 2u) >= 3u)) return false;
                remaining += splits + 1u;
                if (remaining > (data.bitstream.size() - cursor) / 4u) return false;
            } else {
                unsigned state = code >> 2u;
                if (state == 3u) {
                    unsigned extension = 0u;
                    do {
                        if (!nibble(extension)) return false;
                        state += extension;
                        if (state > unsigned(EnforcerBlockerType::ExtruderMax)) return false;
                    } while (extension == 15u);
                }
                if (state > unsigned(max_ebt) || (root && state == 0u)) return false;
                used[state] = true;
            }
            root = false;
        }
    }
    if (cursor != data.bitstream.size() || used != data.used_states)
        return false;
    auto snapshot = std::make_unique<const TriangleSplittingData>(data);
    reset();
    clear_pending_changed_source_facets();
    ++m_seed_fill_selection_revision;
    m_deferred_data = std::move(snapshot);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=triangle_selector_deferred result=retained"
            << " roots=" << data.triangles_to_split.size()
            << " encoded_bits=" << data.bitstream.size()
            << " retained_encoded_bytes=" <<
                uint64_t(m_deferred_data->triangles_to_split.capacity()) * sizeof(TriangleBitStreamMapping) +
                (uint64_t(m_deferred_data->bitstream.capacity()) + 7u) / 8u +
                (uint64_t(m_deferred_data->used_states.capacity()) + 7u) / 8u
            << " triangle_capacity_bytes=" << uint64_t(m_triangles.capacity()) * sizeof(Triangle)
            << " vertex_capacity_bytes=" << uint64_t(m_vertices.capacity()) * sizeof(Vertex)
            << " source_geometry_deferred=" << int(m_source_geometry_deferred);
    });
    return true;
}

void TriangleSelector::ensure_state_materialized() const
{
    if (m_source_geometry_deferred)
        throw std::logic_error("GPU entry source geometry requires admitted detached materialization");
    if (!m_deferred_data) return;
    auto& self = *const_cast<TriangleSelector*>(this);
    auto snapshot = std::move(self.m_deferred_data);
    const uint64_t revision = m_fill_region_revision;
    const uint64_t topology_revision = m_fill_region_topology_revision;
    const uint64_t started = PaintProfiling::timestamp_us();
    try {
        self.deserialize(*snapshot, true);
        // Representation changed, not paint. Existing exact-version proofs
        // remain valid; subsequent edits increment the revision normally.
        self.m_fill_region_revision = revision;
        self.m_fill_region_topology_revision = topology_revision;
    } catch (...) {
        // No consumer may observe a partial decode. Keep the exact payload so
        // serialization/reset/retry stay possible after an allocation failure.
        self.m_deferred_data = std::move(snapshot);
        self.m_fill_region_revision = revision;
        self.m_fill_region_topology_revision = topology_revision;
        throw;
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=triangle_selector_deferred result=materialized"
            << " elapsed_us=" << PaintProfiling::timestamp_us() - started;
    });
}

void TriangleSelector::deserialize(const TriangleSplittingData& data, bool needs_reset, EnforcerBlockerType max_ebt,
    EnforcerBlockerType                                                   to_delete_filament,
    EnforcerBlockerType                                                   replace_filament)
{
    // A live lazy source may never bypass CPU admission via either reset or
    // overlay import. A detached eager candidate performs the complete decode.
    if (m_source_geometry_deferred)
        throw std::logic_error("GPU entry source geometry requires admitted detached deserialization");
    // A non-reset import overlays the existing value, including deferred paint.
    if (!needs_reset)
        ensure_state_materialized();
    ++m_fill_region_revision;
    if (!needs_reset)
        ++m_fill_region_topology_revision;
    if (needs_reset)
        reset(); // dump any current state
    for (auto [triangle_id, ibit] : data.triangles_to_split) {
        if (triangle_id >= int(m_triangles.size())) {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << "array bound:error:triangle_id >= int(m_triangles.size())";
            return;
        }
    }
    // A serialized tree has one root per mapping and one four-bit code per
    // node. Each split appends its children. The old nibble-only estimate can
    // miss the unmapped source facets, causing a huge power-of-two reallocation.
    // For large fresh selectors count split children exactly. This is a linear
    // read of the packed stream, with no temporary node/triangle allocation.
    const size_t encoded_nibbles = data.bitstream.size() / 4;
    const size_t mapped_roots = data.triangles_to_split.size();
    constexpr size_t large_bitstream_threshold = size_t(32u) << 20u;
    const uint64_t reserve_count_started_us = PaintProfiling::timestamp_us();
    size_t triangle_reserve = std::max(m_mesh.its.indices.size(), encoded_nibbles);
    bool exact_triangle_reserve = false;
    const bool fresh_selector =
        m_triangles.size() == m_mesh.its.indices.size();
    if (fresh_selector && data.bitstream.size() % 4 == 0 &&
        encoded_nibbles >= mapped_roots) {
        if (data.bitstream.size() >= large_bitstream_threshold) {
            size_t cursor = 0, node_count = 0, child_count = 0;
            bool valid_count = true;
            auto read_nibble = [&](unsigned& code) {
                TriangleSelectorPreparationScope::checkpoint(TriangleSelectorPreparationScope::Phase::Materialization);
                if (data.bitstream.size() - cursor < 4)
                    return false;
                code = 0;
                for (unsigned bit = 0; bit < 4; ++bit)
                    code |= unsigned(data.bitstream[cursor++]) << bit;
                return true;
            };
            while (cursor < data.bitstream.size() && valid_count) {
                unsigned code = 0;
                valid_count = read_nibble(code);
                if (!valid_count)
                    break;
                ++node_count;
                if ((code & 3u) != 0u) {
                    child_count += (code & 3u) + 1u;
                } else if (code == 0b1100u) {
                    unsigned extension = 0;
                    do {
                        valid_count = read_nibble(extension);
                    } while (valid_count && extension == 0b1111u);
                }
            }
            if (valid_count && node_count >= mapped_roots &&
                node_count - mapped_roots == child_count &&
                child_count <= m_triangles.max_size() - m_triangles.size()) {
                triangle_reserve = m_triangles.size() + child_count;
                exact_triangle_reserve = true;
            }
        }
        if (!exact_triangle_reserve) {
            // State-extension nibbles make this an upper bound for valid data.
            const size_t appended_upper = encoded_nibbles - mapped_roots;
            if (appended_upper <= m_triangles.max_size() - m_triangles.size())
                triangle_reserve = std::max(
                    triangle_reserve, m_triangles.size() + appended_upper);
        }
    }
    const uint64_t reserve_count_us =
        PaintProfiling::timestamp_us() - reserve_count_started_us;
    m_triangles.reserve(triangle_reserve);
    // Number of triangles is twice the number of vertices on a large manifold mesh of genus zero.
    // Here the triangles count account for both the nodes and leaves, thus the following line may overestimate.
    m_vertices.reserve(std::max(m_mesh.its.vertices.size(), m_triangles.size() / 2));

    // Vector to store all parents that have offsprings.
    struct ProcessingInfo {
        int facet_id = 0;
        Vec3i32 neighbors { -1, -1, -1 };
        int processed_children = 0;
        int total_children = 0;
    };
    // Depth-first queue of a source mesh triangle and its childern.
    // kept outside of the loop to avoid re-allocating inside the loop.
    std::vector<ProcessingInfo> parents;

    for (auto [triangle_id, ibit] : data.triangles_to_split) {
        assert(triangle_id < int(m_triangles.size()));
        assert(ibit < int(data.bitstream.size()));
        auto next_nibble = [&data, &ibit = ibit]() {
            TriangleSelectorPreparationScope::checkpoint(TriangleSelectorPreparationScope::Phase::Materialization);
            int n = 0;
            for (int i = 0; i < 4; ++ i)
                n |= data.bitstream[ibit ++] << i;
            return n;
        };

        parents.clear();
        while (true) {
            // Read next triangle info.
            int code = next_nibble();
            int num_of_split_sides = code & 0b11;
            int num_of_children = num_of_split_sides == 0 ? 0 : num_of_split_sides + 1;
            bool is_split = num_of_children != 0;
            // Only valid if not is_split. Value of the second nibble was subtracted by 3, so it is added back.
            auto state =  EnforcerBlockerType::NONE;

            if (!is_split) {
                if ((code & 0b1100) == 0b1100) {
                    int next_code = next_nibble();
                    int num = 0;
                    while (next_code == 0b1111) {
                        num++;
                        next_code = next_nibble();
                    }
                    state = EnforcerBlockerType(next_code + 15 * num + 3); // old:next_nibble() + 3;
                }
                else {
                    state = EnforcerBlockerType(code >> 2);
                }
            }

            // BBS: Handle physical filament deletion
            if (to_delete_filament != EnforcerBlockerType::NONE && state != EnforcerBlockerType::NONE) {
                // CRITICAL: When deleting a physical filament, clear ALL painting states that involve this filament.
                // This includes:
                // 1. Direct painting with the deleted filament (state == to_delete_filament)
                // 2. Mixed filament painting (state > max_ebt) - because mixed filaments contain physical filaments
                // 3. Other physical filaments with ID > to_delete_filament - need ID adjustment
                
                EnforcerBlockerType original_state = state;
                
                if (state == to_delete_filament) {
                    // Direct painting with deleted filament: clear it
                    state = EnforcerBlockerType::NONE;
                    BOOST_LOG_TRIVIAL(info) << "  Clearing direct painting: state=" << (int)original_state 
                                           << " to_delete=" << (int)to_delete_filament;
                } else if (state > max_ebt) {
                    // Mixed filament painting: clear it because composition changed
                    // NOTE: This operation is NOT undoable since the filament is deleted
                    state = EnforcerBlockerType::NONE;
                    BOOST_LOG_TRIVIAL(info) << "  Clearing mixed filament painting: state=" << (int)original_state 
                                           << " max_ebt=" << (int)max_ebt;
                } else if (state > to_delete_filament) {
                    // Other physical filament after the deleted one: adjust ID
                    state = EnforcerBlockerType((int)state - 1);
                    BOOST_LOG_TRIVIAL(info) << "  Adjusting physical filament ID: state=" << (int)original_state 
                                           << " -> " << (int)state;
                }
                // else: state < to_delete_filament, keep unchanged
            }
            
            // BBS: Clear any state that exceeds the maximum (safety check)
            if (state > max_ebt)
                state = EnforcerBlockerType::NONE;

            // Only valid if is_split.
            int special_side = code >> 2;

            // Take care of the first iteration separately, so handling of the others is simpler.
            if (parents.empty()) {
                if (is_split) {
                    // root is split, add it into list of parents and split it.
                    // then go to the next.
                    Vec3i32 neighbors = m_neighbors[triangle_id];
                    parents.push_back({triangle_id, neighbors, 0, num_of_children});
                    m_triangles[triangle_id].set_division(num_of_split_sides, special_side);
                    perform_split(triangle_id, neighbors, EnforcerBlockerType::NONE);
                    continue;
                } else {
                    // root is not split. just set the state and that's it.
                    m_triangles[triangle_id].set_state(state);
                    break;
                }
            }

            // This is not the first iteration. This triangle is a child of last seen parent.
            assert(! parents.empty());
            assert(parents.back().processed_children < parents.back().total_children);

            if (ProcessingInfo& last = parents.back();  is_split) {
                // split the triangle and save it as parent of the next ones.
                const Triangle &tr = m_triangles[last.facet_id];
                int   child_idx = last.total_children - last.processed_children - 1;
                Vec3i32 neighbors = this->child_neighbors(tr, last.neighbors, child_idx);
                int this_idx = tr.children[child_idx];
                m_triangles[this_idx].set_division(num_of_split_sides, special_side);
                perform_split(this_idx, neighbors, EnforcerBlockerType::NONE);
                parents.push_back({this_idx, neighbors, 0, num_of_children});
            } else {
                // this triangle belongs to last split one
                int child_idx = last.total_children - last.processed_children - 1;
                m_triangles[m_triangles[last.facet_id].children[child_idx]].set_state(state);
                ++last.processed_children;
            }

            // If all children of the past parent triangle are claimed, move to grandparent.
            while (parents.back().processed_children == parents.back().total_children) {
                parents.pop_back();

                if (parents.empty())
                    break;

                // And increment the grandparent children counter, because
                // we have just finished that branch and got back here.
                ++parents.back().processed_children;
            }

            // In case we popped back the root, we should be done.
            if (parents.empty())
                break;
        }
    }
    if (data.bitstream.size() >= large_bitstream_threshold) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=triangle_selector_deserialize_capacity"
                << " encoded_nibbles=" << encoded_nibbles
                << " mapped_roots=" << mapped_roots
                << " exact_reserve=" << (exact_triangle_reserve ? 1 : 0)
                << " reserve_count_us=" << reserve_count_us
                << " triangle_reserve=" << triangle_reserve
                << " triangle_size=" << m_triangles.size()
                << " triangle_capacity=" << m_triangles.capacity()
                << " triangle_element_bytes=" << sizeof(Triangle)
                << " vertex_size=" << m_vertices.size()
                << " vertex_capacity=" << m_vertices.capacity()
                << " triangle_capacity_bytes="
                << uint64_t(m_triangles.capacity()) * sizeof(Triangle)
                << " vertex_capacity_bytes="
                << uint64_t(m_vertices.capacity()) * sizeof(Vertex);
        });
    }
}

uint64_t TriangleSelector::StateOnlySyncPlan::owned_bytes() const noexcept
{
    return uint64_t(m_changes.capacity()) * sizeof(LeafStateChange) +
        uint64_t(m_selected.capacity() + m_paint_pending.capacity() + m_render_pending.capacity()) * sizeof(int) +
        uint64_t(m_paint_mask.capacity() + m_render_mask.capacity());
}

bool TriangleSelector::prepare_state_only_deserialize(const TriangleSplittingData& data,
    StateOnlySyncPlan& out, uint64_t byte_budget, StateOnlySyncFailure* failure) const
{
    const uint64_t started = PaintProfiling::timestamp_us();
    uint64_t tree_validation_us = 0, coverage_validation_us = 0;
    uint64_t tree_started_us = 0, coverage_started_us = 0;
    StateOnlySyncPlan plan;
    auto finish = [&](bool ready, const char* reason) {
        if (failure != nullptr) {
            *failure = ready ? StateOnlySyncFailure::None :
                std::strcmp(reason, "topology_mismatch") == 0 ? StateOnlySyncFailure::TopologyMismatch :
                std::strcmp(reason, "unavailable_live_geometry") == 0 ? StateOnlySyncFailure::UnavailableGeometry :
                std::strcmp(reason, "host_budget") == 0 ? StateOnlySyncFailure::HostBudget :
                std::strcmp(reason, "host_allocation") == 0 ? StateOnlySyncFailure::HostAllocation :
                StateOnlySyncFailure::InvalidGeometryOrInput;
        }
        if (tree_started_us != 0u && tree_validation_us == 0u)
            tree_validation_us = PaintProfiling::timestamp_us() - tree_started_us;
        if (coverage_started_us != 0u && coverage_validation_us == 0u)
            coverage_validation_us = PaintProfiling::timestamp_us() - coverage_started_us;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=triangle_selector_state_only_sync operation=prepare"
                << " result=" << (ready ? "ready" : "rejected")
                << " reason=" << reason
                << " verified_nodes=" << plan.m_verified_nodes
                << " verified_leaves=" << plan.m_verified_leaves
                << " changed_leaves=" << plan.m_changes.size()
                << " tree_validation_us=" << tree_validation_us
                << " coverage_validation_us=" << coverage_validation_us
                << " total_us=" << PaintProfiling::timestamp_us() - started;
        });
        return ready;
    };
    // Deferred paint has no live leaf mapping to preserve. The ordinary full
    // handoff remains its fallback; preparation must never materialize it.
    if (m_deferred_data || (m_state_only_snapshot_source != nullptr && !m_state_only_snapshot_complete) ||
        m_orig_size_indices < 0 || m_orig_size_vertices < 0 ||
        size_t(m_orig_size_indices) != m_mesh.its.indices.size() ||
        size_t(m_orig_size_vertices) != m_mesh.its.vertices.size() ||
        m_triangles.size() < size_t(m_orig_size_indices) ||
        m_vertices.size() < size_t(m_orig_size_vertices))
        return finish(false, "unavailable_live_geometry");
    if (data.bitstream.size() % 4u != 0u ||
        data.used_states.size() != size_t(EnforcerBlockerType::ExtruderMax) + 1u)
        return finish(false, "invalid_stream");
    struct HostBudgetExceeded {};
    try {
        uint64_t allocated_bytes = 0u;
        auto reserve_for = [&](auto& values, size_t count, bool exact = false) {
            if (count <= values.capacity()) return;
            using Value = typename std::decay_t<decltype(values)>::value_type;
            const size_t capacity = exact ? count : std::max(count,
                values.capacity() <= size_t(-1) / 2u ? std::max(size_t(8), values.capacity() * 2u) : count);
            const uint64_t previous = uint64_t(values.capacity()) * sizeof(Value);
            const uint64_t required = uint64_t(capacity) * sizeof(Value);
            // reserve may temporarily retain the old allocation while copying.
            if (required > byte_budget || allocated_bytes > byte_budget - required)
                throw HostBudgetExceeded{};
            values.reserve(capacity);
            allocated_bytes = allocated_bytes - previous + uint64_t(values.capacity()) * sizeof(Value);
            if (allocated_bytes > byte_budget) throw HostBudgetExceeded{};
        };
        auto append = [&](auto& values, const auto& value) {
            reserve_for(values, values.size() + 1u);
            values.push_back(value);
        };
        std::array<bool, size_t(EnforcerBlockerType::ExtruderMax) + 1u> used{};
        std::vector<uint8_t> visited;
        reserve_for(visited, m_triangles.size(), true);
        visited.resize(m_triangles.size(), uint8_t(0));
        std::vector<int> pending;
        std::vector<int> changed_roots;
        size_t cursor = 0u, mapping = 0u;
        auto nibble = [&](unsigned& value) {
            if (data.bitstream.size() - cursor < 4u) return false;
            value = 0u;
            for (unsigned bit = 0u; bit < 4u; ++bit)
                value |= unsigned(data.bitstream[cursor++]) << bit;
            return true;
        };
        auto valid_vertex = [&](int vertex) {
            return vertex >= 0 && size_t(vertex) < m_vertices.size();
        };
        auto same_position = [&](int vertex, const Vec3f& expected) {
            return valid_vertex(vertex) && (m_vertices[vertex].v.array() == expected.array()).all();
        };
        auto valid_children = [&](const Triangle& parent, int root) {
            const int sides = parent.number_of_split_sides();
            const int special = parent.special_side();
            if (sides < 1 || sides > 3 || special < 0 || special >= 3 ||
                (sides == 3 && special != 0))
                return false;
            for (int child = 0; child <= sides; ++child) {
                const int index = parent.children[child];
                if (index < m_orig_size_indices || size_t(index) >= m_triangles.size() ||
                    !m_triangles[index].valid() || m_triangles[index].source_triangle != root)
                    return false;
                for (int prior = 0; prior < child; ++prior)
                    if (index == parent.children[prior]) return false;
                for (int vertex : m_triangles[index].verts_idxs)
                    if (!valid_vertex(vertex)) return false;
            }
            const int a = parent.verts_idxs[special];
            const int b = parent.verts_idxs[(special + 1) % 3];
            const int c = parent.verts_idxs[(special + 2) % 3];
            if (!valid_vertex(a) || !valid_vertex(b) || !valid_vertex(c)) return false;
            auto child_is = [&](int child, const std::array<int, 3>& vertices) {
                return m_triangles[parent.children[child]].verts_idxs == vertices;
            };
            auto midpoint_is = [&](int midpoint, int first, int second) {
                return same_position(midpoint, 0.5f * (m_vertices[first].v + m_vertices[second].v));
            };
            const auto& first = m_triangles[parent.children[0]].verts_idxs;
            if (sides == 1) {
                const int bc = first[2];
                return midpoint_is(bc, b, c) && child_is(0, {a, b, bc}) && child_is(1, {bc, c, a});
            }
            const int ab = first[1], ca = first[2];
            if (!midpoint_is(ab, a, b) || !midpoint_is(ca, c, a)) return false;
            if (sides == 2)
                return child_is(0, {a, ab, ca}) && child_is(1, {ab, b, ca}) && child_is(2, {b, c, ca});
            const int bc = m_triangles[parent.children[1]].verts_idxs[2];
            return midpoint_is(bc, b, c) && child_is(0, {a, ab, ca}) &&
                child_is(1, {ab, b, bc}) && child_is(2, {bc, c, ca}) && child_is(3, {ab, bc, ca});
        };
        auto record_state = [&](int facet, EnforcerBlockerType state) {
            ++plan.m_verified_leaves;
            if (m_triangles[facet].get_state() != state) {
                append(plan.m_changes, StateOnlySyncPlan::LeafStateChange{facet, state});
                return true;
            }
            return false;
        };
        tree_started_us = PaintProfiling::timestamp_us();
        for (int root = 0; root < m_orig_size_indices; ++root) {
            const Triangle& source = m_triangles[root];
            if (!source.valid() || source.source_triangle != root)
                return finish(false, "invalid_source_root");
            // Matching the immutable source and every descendant split/vertex
            // tuple proves geometry and the canonical path -> live leaf map.
            for (int corner = 0; corner < 3; ++corner) {
                const int vertex = m_mesh.its.indices[root][corner];
                if (source.verts_idxs[corner] != vertex || vertex < 0 ||
                    size_t(vertex) >= m_mesh.its.vertices.size() ||
                    !same_position(vertex, m_mesh.its.vertices[vertex]))
                    return finish(false, "source_geometry_mismatch");
            }
            if (mapping < data.triangles_to_split.size() &&
                data.triangles_to_split[mapping].triangle_idx < root)
                return finish(false, "invalid_root_mapping");
            const bool mapped = mapping < data.triangles_to_split.size() &&
                data.triangles_to_split[mapping].triangle_idx == root;
            if (!mapped) {
                if (source.is_split()) return finish(false, "topology_mismatch");
                visited[root] = 1u;
                ++plan.m_verified_nodes;
                if (record_state(root, EnforcerBlockerType::NONE)) append(changed_roots, root);
                continue;
            }
            const auto& entry = data.triangles_to_split[mapping++];
            if (entry.bitstream_start_idx < 0 || size_t(entry.bitstream_start_idx) != cursor)
                return finish(false, "invalid_stream_mapping");
            bool root_changed = false;
            pending.clear();
            append(pending, root);
            while (!pending.empty()) {
                const int facet = pending.back();
                pending.pop_back();
                if (facet < 0 || size_t(facet) >= m_triangles.size() || visited[facet] ||
                    !m_triangles[facet].valid() || m_triangles[facet].source_triangle != root)
                    return finish(false, "invalid_leaf_mapping");
                visited[facet] = 1u;
                ++plan.m_verified_nodes;
                const Triangle& triangle = m_triangles[facet];
                unsigned code = 0u;
                if (!nibble(code)) return finish(false, "truncated_stream");
                const unsigned sides = code & 3u, special = code >> 2u;
                if ((sides == 3u && special != 0u) || (sides != 0u && sides != 3u && special >= 3u))
                    return finish(false, "invalid_split_descriptor");
                if (sides != unsigned(triangle.number_of_split_sides()))
                    return finish(false, "topology_mismatch");
                if (sides != 0u) {
                    if (special != unsigned(triangle.special_side()))
                        return finish(false, "topology_mismatch");
                    if (!valid_children(triangle, root))
                        return finish(false, "split_geometry_mismatch");
                    // Serializer visits children sides..0. A stack pushes the
                    // reverse order, preserving each existing leaf index.
                    for (unsigned child = 0; child <= sides; ++child)
                        append(pending, triangle.children[child]);
                } else {
                    unsigned state = code >> 2u;
                    if (state == 3u) {
                        unsigned extension = 0u;
                        do {
                            if (!nibble(extension)) return finish(false, "truncated_state");
                            state += extension;
                            if (state > unsigned(EnforcerBlockerType::ExtruderMax))
                                return finish(false, "invalid_state");
                        } while (extension == 15u);
                    }
                    if (facet == root && state == 0u)
                        return finish(false, "noncanonical_empty_root");
                    used[state] = true;
                    root_changed = record_state(facet, EnforcerBlockerType(state)) || root_changed;
                }
            }
            if (root_changed) append(changed_roots, root);
        }
        tree_validation_us = PaintProfiling::timestamp_us() - tree_started_us;
        if (mapping != data.triangles_to_split.size() || cursor != data.bitstream.size())
            return finish(false, "unconsumed_stream");
        for (size_t state = 0; state < used.size(); ++state)
            if (used[state] != data.used_states[state]) return finish(false, "invalid_used_states");
        coverage_started_us = PaintProfiling::timestamp_us();
        for (size_t facet = 0; facet < m_triangles.size(); ++facet) {
            if (m_triangles[facet].valid() != (visited[facet] != 0u))
                return finish(false, "incomplete_live_tree");
            if (m_triangles[facet].m_selected_by_seed_fill)
                append(plan.m_selected, int(facet));
        }
        coverage_validation_us = PaintProfiling::timestamp_us() - coverage_started_us;
        if (!changed_roots.empty()) {
            // All allocation precedes publication. Preserve pending changes
            // from other operations and prepare the two merged dirty queues.
            auto clone = [&](const auto& source, auto& destination) {
                reserve_for(destination, source.size(), true);
                destination.assign(source.begin(), source.end());
            };
            clone(m_pending_paint_changed_source_facets, plan.m_paint_pending);
            clone(m_pending_render_changed_source_facets, plan.m_render_pending);
            clone(m_pending_paint_changed_source_facet_mask, plan.m_paint_mask);
            clone(m_pending_render_changed_source_facet_mask, plan.m_render_mask);
            auto merge = [&](std::vector<int>& facets, std::vector<uint8_t>& mask) {
                if (mask.size() != size_t(m_orig_size_indices)) {
                    reserve_for(mask, size_t(m_orig_size_indices), true);
                    mask.assign(size_t(m_orig_size_indices), 0u);
                }
                for (int root : changed_roots)
                    if (mask[root] == 0u) { append(facets, root); mask[root] = 1u; }
            };
            merge(plan.m_paint_pending, plan.m_paint_mask);
            merge(plan.m_render_pending, plan.m_render_mask);
        }
        plan.m_owner = m_state_only_snapshot_source != nullptr ? m_state_only_snapshot_source : this;
        plan.m_revision = m_fill_region_revision;
        plan.m_topology_revision = m_fill_region_topology_revision;
        plan.m_dirty_revision = m_pending_changed_source_facets_revision;
        plan.m_selection_revision = m_seed_fill_selection_revision;
        finish(true, "exact_tree_match");
        out = std::move(plan);
        return true;
    } catch (const HostBudgetExceeded&) {
        return finish(false, "host_budget");
    } catch (const std::bad_alloc&) {
        return finish(false, "host_allocation");
    }
}

bool TriangleSelector::state_only_sync_plan_current(const StateOnlySyncPlan& plan) const noexcept
{
    return plan.m_owner == this && !m_deferred_data && !m_source_geometry_deferred && plan.m_revision == m_fill_region_revision &&
        plan.m_topology_revision == m_fill_region_topology_revision &&
        plan.m_dirty_revision == m_pending_changed_source_facets_revision &&
        plan.m_selection_revision == m_seed_fill_selection_revision;
}

bool TriangleSelector::apply_state_only_deserialize(StateOnlySyncPlan& plan) noexcept
{
    if (!state_only_sync_plan_current(plan)) return false;
    for (const auto& change : plan.m_changes)
        m_triangles[change.facet].set_state(change.state);
    if (!plan.m_changes.empty()) {
        m_pending_paint_changed_source_facets.swap(plan.m_paint_pending);
        m_pending_render_changed_source_facets.swap(plan.m_render_pending);
        m_pending_paint_changed_source_facet_mask.swap(plan.m_paint_mask);
        m_pending_render_changed_source_facet_mask.swap(plan.m_render_mask);
        ++m_pending_changed_source_facets_revision;
    }
    ++m_fill_region_revision;
    ++m_seed_fill_selection_revision;
    for (int facet : plan.m_selected)
        m_triangles[facet].m_selected_by_seed_fill = false;
    plan.m_owner = nullptr;
    return true;
}

bool TriangleSelector::can_replace_mutable_state_from(const TriangleSelector& prepared) const noexcept
{
    if (this == &prepared) return true;
    if (&m_mesh != &prepared.m_mesh) return false;
    if (!m_source_geometry_deferred && !prepared.m_source_geometry_deferred)
        return true;
    // A private isolated worker starts with empty eager arrays. It cannot be
    // published as materialized geometry until its source base is complete.
    if (prepared.m_orig_size_vertices < 0 || prepared.m_orig_size_indices < 0 ||
        size_t(prepared.m_orig_size_vertices) != m_mesh.its.vertices.size() ||
        size_t(prepared.m_orig_size_indices) != m_mesh.its.indices.size())
        return false;
    if (prepared.m_source_geometry_deferred)
        return prepared.m_vertices.capacity() == 0u && prepared.m_triangles.capacity() == 0u;
    return !prepared.m_deferred_data &&
        prepared.m_vertices.size() >= size_t(prepared.m_orig_size_vertices) &&
        prepared.m_triangles.size() >= size_t(prepared.m_orig_size_indices);
}

bool TriangleSelector::replace_mutable_state_from(TriangleSelector& prepared) noexcept
{
    if (this == &prepared)
        return true;
    if (!can_replace_mutable_state_from(prepared))
        return false;

    using std::swap;
    m_deferred_data.swap(prepared.m_deferred_data);
    swap(m_source_geometry_deferred, prepared.m_source_geometry_deferred);
    m_vertices.swap(prepared.m_vertices);
    ++m_fill_region_revision;
    ++m_fill_region_topology_revision;
    ++prepared.m_fill_region_revision;
    ++prepared.m_fill_region_topology_revision;
    m_triangles.swap(prepared.m_triangles);
    swap(m_invalid_triangles, prepared.m_invalid_triangles);
    swap(m_orig_size_vertices, prepared.m_orig_size_vertices);
    swap(m_orig_size_indices, prepared.m_orig_size_indices);
    m_cursor.swap(prepared.m_cursor);
    swap(m_paint_op_stats, prepared.m_paint_op_stats);
    swap(m_old_cursor_radius_sqr, prepared.m_old_cursor_radius_sqr);
    m_pending_paint_changed_source_facets.swap(
        prepared.m_pending_paint_changed_source_facets);
    m_pending_paint_changed_source_facet_mask.swap(
        prepared.m_pending_paint_changed_source_facet_mask);
    m_pending_render_changed_source_facets.swap(
        prepared.m_pending_render_changed_source_facets);
    m_pending_render_changed_source_facet_mask.swap(
        prepared.m_pending_render_changed_source_facet_mask);
    swap(m_free_triangles_head, prepared.m_free_triangles_head);
    swap(m_free_vertices_head, prepared.m_free_vertices_head);
    return true;
}
void TriangleSelector::TriangleSplittingData::update_used_states(const size_t bitstream_start_idx) {
    assert(bitstream_start_idx < this->bitstream.size());
    assert(!this->bitstream.empty() && this->bitstream.size() != bitstream_start_idx);
    assert((this->bitstream.size() - bitstream_start_idx) % 4 == 0);

    if (this->bitstream.empty() || this->bitstream.size() == bitstream_start_idx)
        return;

    size_t nibble_idx = bitstream_start_idx;

    auto read_next_nibble = [&data_bitstream = std::as_const(this->bitstream), &nibble_idx]() -> uint8_t {
        assert(nibble_idx + 3 < data_bitstream.size());
        uint8_t code = 0;
        for (size_t bit_idx = 0; bit_idx < 4; ++bit_idx)
            code |= data_bitstream[nibble_idx++] << bit_idx;
        return code;
    };

    while (nibble_idx < this->bitstream.size()) {
        const uint8_t code = read_next_nibble();

        if (const bool is_split = (code & 0b11) != 0; is_split)
            continue;

        // Decode state: must handle chain encoding for states >= 18,
        // matching the logic in TriangleSelector::deserialize().
        // Format: 0xC marker, then chain of 0xF nibbles (each adds +15), 
        // terminated by a non-0xF nibble. state = final_nibble + 15*num_0xF + 3.
        int facet_state;
        if ((code & 0b1100) == 0b1100) {
            int next_code = read_next_nibble();
            int num = 0;
            while (next_code == 0b1111) {
                num++;
                if (nibble_idx >= this->bitstream.size())
                    break;
                next_code = read_next_nibble();
            }
            facet_state = next_code + 15 * num + 3;
        } else {
            facet_state = code >> 2;
        }
        if (facet_state < 0 || facet_state >= int(this->used_states.size()))
            continue;

        this->used_states[facet_state] = true;
    }
}

// Lightweight variant of deserialization, which only tests whether a face of test_state exists.
bool TriangleSelector::has_facets(const TriangleSplittingData &data, const EnforcerBlockerType test_state) {
    // Depth-first queue of a number of unvisited children.
    // Kept outside of the loop to avoid re-allocating inside the loop.
    std::vector<int> parents_children;
    parents_children.reserve(64);
    for (const TriangleBitStreamMapping &triangle_id_and_ibit : data.triangles_to_split) {
        int ibit = triangle_id_and_ibit.bitstream_start_idx;
        assert(ibit < int(data.bitstream.size()));
        auto next_nibble = [&data, &ibit = ibit]() {
            int n = 0;
            for (int i = 0; i < 4; ++ i)
                n |= data.bitstream[ibit ++] << i;
            return n;
        };
        // < 0 -> negative of a number of children
        // >= 0 -> state
        // BBS FIX: Must mirror the chain-encoding used by TriangleSelector::deserialize().
        // For states >= 18 the encoding is: marker 0b1100, then a chain of 0b1111 nibbles
        // (each contributing +15), terminated by a final non-0b1111 nibble whose value is
        // added with +3. The previous implementation only read a single trailing nibble
        // (next_nibble()+3), which caused bitstream desynchronization for any state >= 18
        // (e.g. painting with filament color #19), eventually leading to out-of-bounds
        // reads on data.bitstream and a crash inside next_nibble().
        auto num_children_or_state = [&next_nibble]() -> int {
            int code               = next_nibble();
            int num_of_split_sides = code & 0b11;
            if (num_of_split_sides != 0)
                return - num_of_split_sides - 1;
            if ((code & 0b1100) == 0b1100) {
                int next_code = next_nibble();
                int num       = 0;
                while (next_code == 0b1111) {
                    ++num;
                    next_code = next_nibble();
                }
                return next_code + 15 * num + 3;
            }
            return code >> 2;
        };

        int state = num_children_or_state();
        if (state < 0) {
            // Root is split.
            parents_children.clear();
            parents_children.emplace_back(- state);
            do {
                if (-- parents_children.back() >= 0) {
                    int state = num_children_or_state();
                    if (state < 0)
                        // Child is split.
                        parents_children.emplace_back(- state);
                    else if (state == int(test_state))
                        // Child is not split and a face of test_state was found.
                        return true;
                } else
                    parents_children.pop_back();
            } while (! parents_children.empty());
        } else if (state == int(test_state))
            // Root is not split and a face of test_state was found.
            return true;
    }

    return false;
}

void TriangleSelector::seed_fill_unselect_all_triangles()
{
    // Serialized paint and an unmaterialized clear source contain no transient
    // hover selection. Retiring it must never allocate mutable source geometry.
    if (m_deferred_data || m_source_geometry_deferred)
        return;
    ++m_seed_fill_selection_revision;
    for (Triangle &triangle : m_triangles)
        if (!triangle.is_split())
            triangle.unselect_by_seed_fill();
}

void TriangleSelector::seed_fill_apply_on_triangles(EnforcerBlockerType new_state)
{
    ensure_state_materialized();
    for (Triangle &triangle : m_triangles)
        if (triangle.valid() && !triangle.is_split() &&
            triangle.is_selected_by_seed_fill() && triangle.get_state() != new_state) {
            mark_paint_source_facet_changed(triangle.source_triangle);
            triangle.set_state(new_state);
        }

    for (Triangle &triangle : m_triangles)
        if (triangle.is_split() && triangle.valid()) {
            size_t facet_idx = &triangle - &m_triangles.front();
            remove_useless_children(int(facet_idx));
        }
}

void TriangleSelector::remap_states(const std::vector<unsigned int> &remap)
{
    ensure_state_materialized();
    ++m_fill_region_revision;
    if (remap.empty())
        return;
    for (Triangle &tr : m_triangles) {
        if (!tr.valid() || tr.is_split())
            continue;
        const int old_state = int(tr.get_state());
        if (old_state == int(EnforcerBlockerType::NONE))
            continue; // NONE (0) stays NONE
        // remap is 0-indexed: remap[old_state - 1] gives new filament ID (0 = clear to NONE)
        const int idx = old_state - 1;
        if (idx < 0 || idx >= int(remap.size())) {
            // Out of range - clear the state
            tr.set_state(EnforcerBlockerType::NONE);
        } else {
            tr.set_state(EnforcerBlockerType(remap[idx]));
        }
    }
}

TriangleSelector::Cursor::Cursor(const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
    : source{source_}, trafo{trafo_.cast<float>()}, clipping_plane{clipping_plane_}
{
    Vec3d sf = Geometry::Transformation(trafo_).get_scaling_factor();
    if (is_approx(sf(0), sf(1)) && is_approx(sf(1), sf(2))) {
        radius          = float(radius_world / sf(0));
        radius_sqr      = float(Slic3r::sqr(radius_world / sf(0)));
        uniform_scaling = true;
    } else {
        // In case that the transformation is non-uniform, all checks whether
        // something is inside the cursor should be done in world coords.
        // First transform source in world coords and remember that we did this.
        source          = trafo * source;
        uniform_scaling = false;
        radius          = radius_world;
        radius_sqr      = Slic3r::sqr(radius_world);
        trafo_normal    = trafo.linear().inverse().transpose();
    }
}

TriangleSelector::SinglePointCursor::SinglePointCursor(const Vec3f& center_, const Vec3f& source_, float radius_world, const Transform3d& trafo_, const ClippingPlane &clipping_plane_)
    : center{center_}, Cursor(source_, radius_world, trafo_, clipping_plane_)
{
    // In case that the transformation is non-uniform, all checks whether
    // something is inside the cursor should be done in world coords.
    // Because of the center is transformed.
    if (!uniform_scaling)
        center = trafo * center;

    // Calculate dir, in whatever coords is appropriate.
    dir = (center - source).normalized();
}

TriangleSelector::DoublePointCursor::DoublePointCursor(const Vec3f &first_center_, const Vec3f &second_center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
    : first_center{first_center_}, second_center{second_center_}, Cursor(source_, radius_world, trafo_, clipping_plane_)
{
    if (!uniform_scaling) {
        first_center  = trafo * first_center_;
        second_center = trafo * second_center_;
    }

    // Calculate dir, in whatever coords is appropriate.
    dir = (first_center - source).normalized();
}

// Returns true if clipping plane is not active or if the point not clipped by clipping plane.
inline static bool is_mesh_point_not_clipped(const Vec3f &point, const TriangleSelector::ClippingPlane &clipping_plane)
{
    return !clipping_plane.is_active() || !clipping_plane.is_mesh_point_clipped(point);
}

// Is a point (in mesh coords) inside a Sphere cursor?
bool TriangleSelector::Sphere::is_mesh_point_inside(const Vec3f &point) const
{
    const Vec3f transformed_point = uniform_scaling ? point : Vec3f(trafo * point);
    if ((center - transformed_point).squaredNorm() < radius_sqr)
        return is_mesh_point_not_clipped(point, clipping_plane);

    return false;
}

// Is a point (in mesh coords) inside a Circle cursor?
bool TriangleSelector::Circle::is_mesh_point_inside(const Vec3f &point) const
{
    const Vec3f transformed_point = uniform_scaling ? point : Vec3f(trafo * point);
    const Vec3f diff              = center - transformed_point;

    if ((diff - diff.dot(dir) * dir).squaredNorm() < radius_sqr)
        return is_mesh_point_not_clipped(point, clipping_plane);

    return false;
}

// Is a point (in mesh coords) inside a Capsule3D cursor?
bool TriangleSelector::Capsule3D::is_mesh_point_inside(const Vec3f &point) const
{
    const Vec3f transformed_point  = uniform_scaling ? point : Vec3f(trafo * point);
    const Vec3f first_center_diff  = this->first_center - transformed_point;
    const Vec3f second_center_diff = this->second_center - transformed_point;
    if (first_center_diff.squaredNorm() < this->radius_sqr || second_center_diff.squaredNorm() < this->radius_sqr)
        return is_mesh_point_not_clipped(point, clipping_plane);

    // First, check if the point pt is laying between planes defined by first_center and second_center.
    // Then check if it is inside the cylinder between first_center and second_center.
    const Vec3f centers_diff = this->second_center - this->first_center;
    if (first_center_diff.dot(centers_diff) <= 0.f && second_center_diff.dot(centers_diff) >= 0.f && (first_center_diff.cross(centers_diff).norm() / centers_diff.norm()) <= this->radius)
        return is_mesh_point_not_clipped(point, clipping_plane);

    return false;
}

// Is a point (in mesh coords) inside a Capsule2D cursor?
bool TriangleSelector::Capsule2D::is_mesh_point_inside(const Vec3f &point) const
{
    const Vec3f transformed_point           = uniform_scaling ? point : Vec3f(trafo * point);
    const Vec3f first_center_diff           = this->first_center - transformed_point;
    const Vec3f first_center_diff_projected = first_center_diff - first_center_diff.dot(this->dir) * this->dir;
    if (first_center_diff_projected.squaredNorm() < this->radius_sqr)
        return is_mesh_point_not_clipped(point, clipping_plane);

    const Vec3f second_center_diff           = this->second_center - transformed_point;
    const Vec3f second_center_diff_projected = second_center_diff - second_center_diff.dot(this->dir) * this->dir;
    if (second_center_diff_projected.squaredNorm() < this->radius_sqr)
        return is_mesh_point_not_clipped(point, clipping_plane);

    const Vec3f centers_diff           = this->second_center - this->first_center;
    const Vec3f centers_diff_projected = centers_diff - centers_diff.dot(this->dir) * this->dir;

    // First, check if the point is laying between first_center and second_center.
    if (first_center_diff_projected.dot(centers_diff_projected) <= 0.f && second_center_diff_projected.dot(centers_diff_projected) >= 0.f) {
        // Vector in the direction of line |AD| of the rectangle that intersects the circle with the center in first_center.
        const Vec3f rectangle_da_dir              = centers_diff.cross(this->dir);
        // Vector pointing from first_center to the point 'A' of the rectangle.
        const Vec3f first_center_rectangle_a_diff = rectangle_da_dir.normalized() * this->radius;
        const Vec3f rectangle_a                   = this->first_center - first_center_rectangle_a_diff;
        const Vec3f rectangle_d                   = this->first_center + first_center_rectangle_a_diff;
        // Now check if the point is laying inside the rectangle between circles with centers in first_center and second_center.
        if ((rectangle_a - transformed_point).dot(rectangle_da_dir) <= 0.f && (rectangle_d - transformed_point).dot(rectangle_da_dir) >= 0.f)
            return is_mesh_point_not_clipped(point, clipping_plane);
    }

    return false;
}

// p1, p2, p3 are in mesh coords!
static bool is_circle_pointer_inside_triangle(const Vec3f &p1_, const Vec3f &p2_, const Vec3f &p3_, const Vec3f &center, const Vec3f &dir, const bool uniform_scaling, const Transform3f &trafo) {
    const Vec3f& q1 = center + dir;
    const Vec3f& q2 = center - dir;

    auto signed_volume_sign = [](const Vec3f& a, const Vec3f& b,
                                 const Vec3f& c, const Vec3f& d) -> bool {
        return ((b-a).cross(c-a)).dot(d-a) > 0.;
    };

    // In case the object is non-uniformly scaled, do the check in world coords.
    const Vec3f& p1 = uniform_scaling ? p1_ : Vec3f(trafo * p1_);
    const Vec3f& p2 = uniform_scaling ? p2_ : Vec3f(trafo * p2_);
    const Vec3f& p3 = uniform_scaling ? p3_ : Vec3f(trafo * p3_);

    if (signed_volume_sign(q1,p1,p2,p3) == signed_volume_sign(q2,p1,p2,p3))
        return false;

    bool pos = signed_volume_sign(q1,q2,p1,p2);
    return signed_volume_sign(q1,q2,p2,p3) == pos && signed_volume_sign(q1,q2,p3,p1) == pos;
}

// p1, p2, p3 are in mesh coords!
bool TriangleSelector::SinglePointCursor::is_pointer_in_triangle(const Vec3f &p1_, const Vec3f &p2_, const Vec3f &p3_) const
{
    return is_circle_pointer_inside_triangle(p1_, p2_, p3_, center, dir, uniform_scaling, trafo);
}

// p1, p2, p3 are in mesh coords!
bool TriangleSelector::DoublePointCursor::is_pointer_in_triangle(const Vec3f &p1_, const Vec3f &p2_, const Vec3f &p3_) const
{
    return is_circle_pointer_inside_triangle(p1_, p2_, p3_, first_center, dir, uniform_scaling, trafo) ||
           is_circle_pointer_inside_triangle(p1_, p2_, p3_, second_center, dir, uniform_scaling, trafo);
}

bool line_plane_intersection(const Vec3f &line_a, const Vec3f &line_b, const Vec3f &plane_origin, const Vec3f &plane_normal, Vec3f &out_intersection)
{
    Vec3f line_dir      = line_b - line_a;
    float t_denominator = plane_normal.dot(line_dir);
    if (t_denominator == 0.f)
        return false;

    // Compute 'd' in plane equation by using some point (origin) on the plane
    float plane_d = plane_normal.dot(plane_origin);
    if (float t = (plane_d - plane_normal.dot(line_a)) / t_denominator; t >= 0.f && t <= 1.f) {
        out_intersection = line_a + t * line_dir;
        return true;
    }

    return false;
}

bool TriangleSelector::Capsule3D::is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const
{
    std::array<Vec3f, 3> pts;
    for (int i = 0; i < 3; ++i) {
        pts[i] = vertices[tr.verts_idxs[i]].v;
        if (!this->uniform_scaling)
            pts[i] = this->trafo * pts[i];
    }

    for (int side = 0; side < 3; ++side) {
        const Vec3f &edge_a = pts[side];
        const Vec3f &edge_b = pts[side < 2 ? side + 1 : 0];
        if (test_line_inside_capsule(edge_a, edge_b, this->first_center, this->second_center, this->radius))
            return true;
    }

    return false;
}

// Is edge inside cursor?
bool TriangleSelector::Capsule2D::is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const
{
    std::array<Vec3f, 3> pts;
    for (int i = 0; i < 3; ++i) {
        pts[i] = vertices[tr.verts_idxs[i]].v;
        if (!this->uniform_scaling)
            pts[i] = this->trafo * pts[i];
    }

    const Vec3f centers_diff                  = this->second_center - this->first_center;
    // Vector in the direction of line |AD| of the rectangle that intersects the circle with the center in first_center.
    const Vec3f rectangle_da_dir              = centers_diff.cross(this->dir);
    // Vector pointing from first_center to the point 'A' of the rectangle.
    const Vec3f first_center_rectangle_a_diff = rectangle_da_dir.normalized() * this->radius;
    const Vec3f rectangle_a                   = this->first_center - first_center_rectangle_a_diff;
    const Vec3f rectangle_d                   = this->first_center + first_center_rectangle_a_diff;

    auto edge_inside_rectangle = [&self = std::as_const(*this), &centers_diff](const Vec3f &edge_a, const Vec3f &edge_b, const Vec3f &plane_origin, const Vec3f &plane_normal) -> bool {
        Vec3f intersection(-1.f, -1.f, -1.f);
        if (line_plane_intersection(edge_a, edge_b, plane_origin, plane_normal, intersection)) {
            // Now check if the intersection point is inside the rectangle. That means it is between 'first_center' and 'second_center', resp. between 'A' and 'B'.
            if (self.first_center.dot(centers_diff) <= intersection.dot(centers_diff) && intersection.dot(centers_diff) <= self.second_center.dot(centers_diff))
                return true;
        }
        return false;
    };

    for (int side = 0; side < 3; ++side) {
        const Vec3f &edge_a     = pts[side];
        const Vec3f &edge_b     = pts[side < 2 ? side + 1 : 0];
        const Vec3f  edge_dir   = edge_b - edge_a;
        const Vec3f  edge_dir_n = edge_dir.normalized();

        float t1      = (this->first_center - edge_a).dot(edge_dir_n);
        float t2      = (this->second_center - edge_a).dot(edge_dir_n);
        Vec3f vector1 = edge_a + t1 * edge_dir_n - this->first_center;
        Vec3f vector2 = edge_a + t2 * edge_dir_n - this->second_center;

        // Vectors vector1 and vector2 are 3D vector from centers to the intersections. What we want to
        // measure is length of its projection onto plane perpendicular to dir.
        if (float dist = vector1.squaredNorm() - std::pow(vector1.dot(this->dir), 2.f); dist < this->radius_sqr && t1 >= 0.f && t1 <= edge_dir.norm())
            return true;

        if (float dist = vector2.squaredNorm() - std::pow(vector2.dot(this->dir), 2.f); dist < this->radius_sqr && t2 >= 0.f && t2 <= edge_dir.norm())
            return true;

        // Check if the edge is passing through the rectangle between first_center and second_center.
        if (edge_inside_rectangle(edge_a, edge_b, rectangle_a, (rectangle_d - rectangle_a)) || edge_inside_rectangle(edge_a, edge_b, rectangle_d, (rectangle_a - rectangle_d)))
            return true;
    }

    return false;
}

void TriangleSelector::build_source_facet_state_summary(std::vector<SourceFacetStateSummary>& out_states) const
{
    ensure_state_materialized();
    out_states.clear();
    out_states.resize(static_cast<size_t>(m_orig_size_indices));
    constexpr size_t kParallelFacetSummaryThreshold = 16u * 1024u;
    if (out_states.size() < kParallelFacetSummaryThreshold) {
        for (int facet_idx = 0; facet_idx < m_orig_size_indices; ++facet_idx)
            this->query_source_facet_state_summary(
                facet_idx, out_states[static_cast<size_t>(facet_idx)]);
        return;
    }

    // query_source_facet_state_summary() is a const traversal with
    // invocation-local scratch. Each worker writes one disjoint summary slot,
    // so a whole-model mirror rebuild does not serialize millions of facets.
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0u, out_states.size(),
                                   kParallelFacetSummaryThreshold),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t facet_idx = range.begin(); facet_idx < range.end();
                 ++facet_idx)
                this->query_source_facet_state_summary(
                    static_cast<int>(facet_idx), out_states[facet_idx]);
        });
}

bool TriangleSelector::query_source_facet_state_summary(int facet_idx, SourceFacetStateSummary& out_state) const
{
    ensure_state_materialized();
    out_state = {};
    if (facet_idx < 0 || facet_idx >= m_orig_size_indices)
        return false;

    std::vector<int> leaf_triangles;
    this->get_leaf_triangles_for_source_facet(facet_idx, leaf_triangles);
    if (leaf_triangles.empty())
        return false;

    const Triangle& first_triangle = m_triangles[leaf_triangles.front()];
    const uint32_t first_state = static_cast<uint32_t>(first_triangle.get_state());
    out_state.state = first_state;
    out_state.mixed = false;

    for (size_t idx = 1; idx < leaf_triangles.size(); ++idx) {
        const Triangle& leaf_triangle = m_triangles[leaf_triangles[idx]];
        if (static_cast<uint32_t>(leaf_triangle.get_state()) != first_state) {
            out_state.mixed = true;
            break;
        }
    }

    return true;
}

bool TriangleSelector::query_source_facet_state_at_barycentric(int facet_idx, const Vec3f& barycentric, EnforcerBlockerType& out_state) const
{
    ensure_state_materialized();
    out_state = EnforcerBlockerType::NONE;
    const int leaf_idx = select_unsplit_triangle_at_barycentric(barycentric, facet_idx);
    if (leaf_idx < 0 || leaf_idx >= int(m_triangles.size()))
        return false;

    const Triangle& leaf_triangle = m_triangles[leaf_idx];
    if (!leaf_triangle.valid() || leaf_triangle.is_split())
        return false;

    out_state = leaf_triangle.get_state();
    return true;
}
} // namespace Slic3r
