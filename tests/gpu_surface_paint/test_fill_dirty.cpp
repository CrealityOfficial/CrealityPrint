#include "libslic3r/TriangleSelector.hpp"
#include "nanosvg/nanosvg.h"
#include <algorithm>
#include <iostream>
#include <set>
#include <stdexcept>

using namespace Slic3r;

static void require(bool value, const char* message)
{
    if (!value)
        throw std::runtime_error(message);
}

struct FillProbe : TriangleSelector {
    using TriangleSelector::TriangleSelector;
    Vec3f center(int leaf) const {
        const auto& t = m_triangles[leaf];
        return (m_vertices[t.verts_idxs[0]].v + m_vertices[t.verts_idxs[1]].v +
                m_vertices[t.verts_idxs[2]].v) / 3.f;
    }
    int source(int leaf) const { return m_triangles[leaf].source_triangle; }
    EnforcerBlockerType state(int leaf) const { return m_triangles[leaf].get_state(); }
    std::set<int> selected() const {
        std::set<int> out;
        for (int i = 0; i < int(m_triangles.size()); ++i)
            if (m_triangles[i].valid() && !m_triangles[i].is_split() &&
                m_triangles[i].is_selected_by_seed_fill()) out.insert(i);
        return out;
    }
};

static void check_same_color_fill()
{
    indexed_triangle_set its;
    its.vertices = {Vec3f(0,0,0), Vec3f(2,0,0), Vec3f(0,2,0), Vec3f(2,2,0), Vec3f(2,0,2),
                    Vec3f(8,0,0), Vec3f(9,0,0), Vec3f(8,1,0)};
    its.indices = {Vec3i32(0,1,2), Vec3i32(2,1,3), Vec3i32(3,1,4), Vec3i32(5,6,7)};
    TriangleMesh mesh(its);
    FillProbe selector(mesh);
    const auto seed = selector.center(0);
    selector.bucket_fill_select_triangles(seed, 0, {}, 30.f, true, true);
    require(selector.selected() == std::set<int>({0,1}), "edge detection must stop at the folded face");
    selector.bucket_fill_select_triangles(seed, 0, {}, -1.f, true, true);
    require(selector.selected() == std::set<int>({0,1,2}),
            "same-color fill must cross folds, include default color, and exclude disconnected faces");

    const TriangleSelector::ClippingPlane clip(std::array<float, 4>{0,0,1,0.5f});
    selector.bucket_fill_select_triangles(seed, 0, clip, -1.f, true, true);
    require(selector.selected() == std::set<int>({0,1}), "same-color fill must respect clipped neighboring faces");
    selector.set_facet(1, EnforcerBlockerType(2));
    selector.bucket_fill_select_triangles(seed, 0, {}, -1.f, true, true);
    require(selector.selected() == std::set<int>({0}), "different painted color must block same-color propagation");

    FillProbe split_selector(mesh);
    TriangleSelector::SourceFacetMicroCellImport split;
    split.facet_idx = 1; split.subdivision_level = 2;
    split.cell_states = {{Vec3f(4,1,1)/6.f, EnforcerBlockerType(2)},
        {Vec3f(1,4,1)/6.f, EnforcerBlockerType(0)}, {Vec3f(1,1,4)/6.f, EnforcerBlockerType(0)},
        {Vec3f(1,1,1)/3.f, EnforcerBlockerType(0)}};
    require(split_selector.import_source_facet_micro_cells_atomic({split}).success,
            "mixed split-color fixture admission");
    TriangleSelector::FillRegionGraph graph;
    require(split_selector.build_fill_region_graph(-1.f, false, 16u << 20, graph),
            "same-color GPU graph admission");
    // Compare CPU reachability with the exact graph consumed by GPU components.
    for (uint32_t seed_node = 0; seed_node < graph.facets.size(); ++seed_node) {
        std::set<uint32_t> visited;
        std::vector<uint32_t> pending{seed_node};
        std::set<int> expected;
        while (!pending.empty()) {
            const uint32_t node = pending.back(); pending.pop_back();
            if (!visited.insert(node).second) continue;
            expected.insert(graph.facets[node]);
            for (uint32_t edge = graph.offsets[node]; edge < graph.offsets[node + 1]; ++edge)
                pending.push_back(graph.neighbors[edge]);
        }
        const int leaf = graph.facets[seed_node];
        split_selector.bucket_fill_select_triangles(split_selector.center(leaf),
            split_selector.source(leaf), {}, -1.f, true, true);
        require(split_selector.selected() == expected, "same-color GPU/CPU split-edge reachability differs");
        for (int selected : expected)
            require(split_selector.state(selected) == split_selector.state(leaf),
                    "same-color graph crossed a painted subtriangle boundary");
    }
    std::vector<SurfacePaintCellKey> keys;
    require(split_selector.fill_region_cell_keys(graph, 16u << 20, keys) &&
            keys.size() == graph.facets.size(), "same-color GPU region must address split leaves exactly");
    split_selector.bucket_fill_select_triangles(seed, 0, {}, -1.f, true, true);
    split_selector.seed_fill_apply_on_triangles(EnforcerBlockerType(4));
    EnforcerBlockerType retained;
    require(split_selector.query_source_facet_state_at_barycentric(1, Vec3f(4,1,1)/6.f, retained) &&
            retained == EnforcerBlockerType(2), "same-color fill overwrote a differently painted child");
    require(split_selector.query_source_facet_state_at_barycentric(2, Vec3f::Constant(1.f/3.f), retained) &&
            retained == EnforcerBlockerType(4), "same-color fill failed to reach fold through split neighbors");
    require(split_selector.query_source_facet_state_at_barycentric(3, Vec3f::Constant(1.f/3.f), retained) &&
            retained == EnforcerBlockerType(0), "same-color fill changed a disconnected region");
}

int main()
{
    check_same_color_fill();
    indexed_triangle_set its;
    its.vertices = {Vec3f(0, 0, 0), Vec3f(10, 0, 0), Vec3f(0, 10, 0),
                    Vec3f(20, 0, 0), Vec3f(30, 0, 0), Vec3f(20, 10, 0)};
    its.indices = {Vec3i32(0, 1, 2), Vec3i32(3, 4, 5)};
    TriangleMesh mesh(its);
    TriangleSelector selector(mesh);
    const auto blue = EnforcerBlockerType(2);
    const auto orange = EnforcerBlockerType(4);
    const Transform3d identity = Transform3d::Identity();
    const TriangleSelector::ClippingPlane clip;
    std::vector<int> dirty;

    // An unsplit fill must notify both the color mirror and render cache.
    selector.bucket_fill_select_triangles(Vec3f(1, 1, 0), 0, clip, 30.f, true);
    selector.consume_pending_render_changed_source_facets(dirty);
    selector.seed_fill_apply_on_triangles(orange);
    selector.consume_pending_paint_changed_source_facets(dirty);
    require(dirty == std::vector<int>{0}, "fill must mark its source facet");
    selector.consume_pending_render_changed_source_facets(dirty);
    require(dirty == std::vector<int>{0}, "fill must invalidate rendered colors");
    selector.seed_fill_apply_on_triangles(orange);
    selector.consume_pending_paint_changed_source_facets(dirty);
    require(dirty.empty(), "same-color fill must not report a paint change");

    // Fill a subdivided leaf after a real brush operation. Notifications must
    // identify the original facet, not the appended child triangle index.
    auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(
        Vec3f(22, 2, 0), Vec3f(22, 2, 10), 0.8f,
        TriangleSelector::CursorType::SPHERE, identity, clip);
    selector.select_patch(1, std::move(cursor), blue, identity, true);
    TriangleSelector::SourceFacetStateSummary summary;
    require(selector.query_source_facet_state_summary(1, summary) && summary.mixed,
            "brush fixture must contain mixed subfacet colors");
    selector.consume_pending_paint_changed_source_facets(dirty);
    selector.bucket_fill_select_triangles(Vec3f(22, 2, 0), 1, clip, 30.f, true, true);
    selector.consume_pending_render_changed_source_facets(dirty);
    selector.seed_fill_apply_on_triangles(orange);
    selector.consume_pending_paint_changed_source_facets(dirty);
    require(dirty == std::vector<int>{1}, "split fill must mark original facet");
    selector.consume_pending_render_changed_source_facets(dirty);
    require(dirty == std::vector<int>{1}, "split fill must invalidate rendering");
    require(selector.query_source_facet_state_summary(1, summary) && summary.mixed,
            "fill must preserve the unselected subfacet color");
    EnforcerBlockerType state;
    require(selector.query_source_facet_state_at_barycentric(1, Vec3f(.6f, .2f, .2f), state)
                && state == orange, "filled brush region must be orange");
    std::cout << "PASS same-color CPU/GPU graph parity, split/color/clipping boundaries, fill dirty tracking\n";
}
