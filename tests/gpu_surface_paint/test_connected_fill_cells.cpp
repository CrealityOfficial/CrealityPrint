#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHierarchy.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/AABBMesh.hpp"
#include "fixtures/cone_single_color.hpp"
#include "RegressionMetrics.hpp"
#include "ClippedFillAdapter.hpp"
#include "nanosvg/nanosvg.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Slic3r;
using GpuPaintTest::CaseMetrics;
using Seed = TriangleSelector::FillRegionSeed;
using FillReport = TriangleSelector::FillRegionCellsReport;

static void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

struct FillProbe : TriangleSelector {
    using TriangleSelector::TriangleSelector;

    Vec3f center(int node) const
    {
        const auto& triangle = m_triangles.at(size_t(node));
        return (m_vertices[triangle.verts_idxs[0]].v + m_vertices[triangle.verts_idxs[1]].v +
            m_vertices[triangle.verts_idxs[2]].v) / 3.f;
    }
    Seed seed(int leaf) const { return {center(leaf), m_triangles.at(size_t(leaf)).source_triangle}; }
    int world_leaf(const Seed& seed) const { return select_unsplit_triangle(seed.hit, seed.source_facet); }
    uint32_t state(int leaf) const { return uint32_t(m_triangles.at(size_t(leaf)).get_state()); }
    bool clipped(int leaf,const ClippingPlane& clip) const
    {
        const auto& triangle=m_triangles.at(size_t(leaf));
        for(int vertex:triangle.verts_idxs)
            if(clip.is_mesh_point_clipped(m_vertices.at(size_t(vertex)).v))return true;
        return false;
    }
    size_t nodes() const noexcept { return m_triangles.size(); }
    size_t roots() const noexcept { return size_t(m_orig_size_indices); }
    int first_leaf(int root, int wanted_state = -1) const
    {
        for (size_t i = 0; i < m_triangles.size(); ++i) {
            const auto& triangle = m_triangles[i];
            if (triangle.valid() && !triangle.is_split() && triangle.source_triangle == root &&
                (wanted_state < 0 || int(triangle.get_state()) == wanted_state)) return int(i);
        }
        throw std::runtime_error("fixture has no requested leaf");
    }
    std::vector<uint8_t> selected() const
    {
        std::vector<uint8_t> result(m_triangles.size(), 0u);
        for (size_t i = 0; i < m_triangles.size(); ++i) {
            const auto& triangle = m_triangles[i];
            result[i] = uint8_t(triangle.valid() && !triangle.is_split() && triangle.is_selected_by_seed_fill());
        }
        return result;
    }
    void mark_existing_selection()
    {
        for (size_t i = 0; i < m_triangles.size(); ++i)
            if (m_triangles[i].valid() && !m_triangles[i].is_split() && i % 3u == 0u)
                m_triangles[i].select_by_seed_fill();
        notify_seed_fill_selection_changed();
    }
    struct Geometry {
        uint64_t digest = 1469598103934665603ull;
        const void* triangles = nullptr;
        const void* vertices = nullptr;
        size_t triangle_capacity = 0u, vertex_capacity = 0u;
        bool operator==(const Geometry& other) const
        {
            return digest == other.digest && triangles == other.triangles && vertices == other.vertices &&
                triangle_capacity == other.triangle_capacity && vertex_capacity == other.vertex_capacity;
        }
    };
    Geometry geometry() const
    {
        Geometry result;
        result.triangles = m_triangles.data(); result.vertices = m_vertices.data();
        result.triangle_capacity = m_triangles.capacity(); result.vertex_capacity = m_vertices.capacity();
        const auto add = [&](uint64_t value) { result.digest = (result.digest ^ value) * 1099511628211ull; };
        add(m_orig_size_indices); add(m_orig_size_vertices); add(m_invalid_triangles);
        add(m_triangles.size()); add(m_vertices.size());
        for (const auto& triangle : m_triangles) {
            add(triangle.valid()); add(uint32_t(triangle.source_triangle)); add(triangle.number_of_split_sides());
            add(triangle.is_split() ? triangle.special_side() : 0u);
            for (const int vertex : triangle.verts_idxs) add(uint32_t(vertex));
            if (triangle.is_split())
                for (int child = 0; child <= triangle.number_of_split_sides(); ++child)
                    add(uint32_t(triangle.children[child]));
            else add(uint32_t(triangle.get_state()));
        }
        for (const auto& vertex : m_vertices) {
            add(uint32_t(vertex.ref_cnt));
            for (int axis = 0; axis < 3; ++axis) {
                uint32_t bits; const float value = vertex.v(axis);
                std::memcpy(&bits, &value, sizeof(bits)); add(bits);
            }
        }
        return result;
    }
    template<class Function> void each_leaf(Function&& function) const
    {
        struct Pending { int node; SurfacePaintCellKey key; };
        std::vector<Pending> pending;
        for (int root = 0; root < m_orig_size_indices; ++root) {
            pending.push_back({root, surface_paint_root_cell_key(uint32_t(root))});
            while (!pending.empty()) {
                const auto item = pending.back(); pending.pop_back();
                const auto& triangle = m_triangles.at(size_t(item.node));
                require(triangle.valid(), "independent fixture addressing found an invalid node");
                if (!triangle.is_split()) { function(item.node, item.key); continue; }
                require(triangle.number_of_split_sides() == 3 && triangle.special_side() == 0,
                    "independent logical addressing requires the canonical four-child fixture");
                for (uint8_t child = 0; child < 4; ++child) {
                    const auto logical = SurfacePaintChild(child);
                    SurfacePaintCellKey key;
                    require(surface_paint_child_cell_key(item.key, logical, key), "fixture child key overflow");
                    pending.push_back({triangle.children[surface_paint_triangle_selector_child_index(logical)], key});
                }
            }
        }
    }
};

static TriangleMesh folded_mesh()
{
    indexed_triangle_set source;
    source.vertices = {Vec3f(0,0,0), Vec3f(2,0,0), Vec3f(0,2,0), Vec3f(2,2,0), Vec3f(2,0,2),
        Vec3f(8,0,0), Vec3f(9,0,0), Vec3f(8,1,0)};
    source.indices = {Vec3i32(0,1,2), Vec3i32(2,1,3), Vec3i32(3,1,4), Vec3i32(5,6,7)};
    return TriangleMesh(source);
}

static TriangleMesh one_triangle()
{
    indexed_triangle_set source;
    source.vertices = {Vec3f(0,0,0), Vec3f(128,0,0), Vec3f(0,128,0)};
    source.indices = {Vec3i32(0,1,2)};
    return TriangleMesh(source);
}

static void nibble(TriangleSelector::TriangleSplittingData& data, unsigned value)
{
    for (unsigned bit = 0u; bit < 4u; ++bit) data.bitstream.push_back((value & (1u << bit)) != 0u);
}

struct TreeRule {
    uint32_t root = 0u;
    unsigned depth = 0u;
    std::function<uint32_t(const SurfacePaintCellKey&)> color;
};

static TriangleSelector::TriangleSplittingData trees(const std::vector<TreeRule>& rules)
{
    TriangleSelector::TriangleSplittingData data;
    for (const auto& rule : rules) {
        data.triangles_to_split.emplace_back(int(rule.root), int(data.bitstream.size()));
        const std::function<void(const SurfacePaintCellKey&)> encode = [&](const SurfacePaintCellKey& key) {
            if (key.level < rule.depth) {
                nibble(data, 3u);
                // The established selector serialization stores children in
                // reverse physical order. Only addressing is shared with the
                // hierarchy API; the fill reference below remains bucket fill.
                for (int physical = 3; physical >= 0; --physical)
                    for (uint8_t logical = 0u; logical < 4u; ++logical)
                        if (surface_paint_triangle_selector_child_index(SurfacePaintChild(logical)) == physical) {
                            SurfacePaintCellKey child;
                            require(surface_paint_child_cell_key(key, SurfacePaintChild(logical), child), "fixture depth");
                            encode(child);
                        }
                return;
            }
            unsigned state = rule.color(key);
            require(state <= 64u, "fixture printable state range");
            data.used_states[state] = true;
            if (state < 3u) nibble(data, state << 2u);
            else {
                nibble(data, 12u); state -= 3u;
                while (state >= 15u) { nibble(data, 15u); state -= 15u; }
                nibble(data, state);
            }
        };
        encode(surface_paint_root_cell_key(rule.root));
    }
    return data;
}

static TreeRule uniform(uint32_t root, unsigned depth, uint32_t color)
{ return {root, depth, [color](const auto&) { return color; }}; }

struct ImmutableState {
    TriangleSelector::TriangleSplittingData serialized;
    FillProbe::Geometry geometry;
    std::vector<uint8_t> selected;
    uint64_t revision = 0u, topology = 0u, selection_revision = 0u;
    explicit ImmutableState(const FillProbe& selector)
        : serialized(selector.serialize()), geometry(selector.geometry()), selected(selector.selected()),
          revision(selector.fill_region_revision()), topology(selector.fill_region_topology_revision()),
          selection_revision(selector.seed_fill_selection_revision()) {}
    void check(const FillProbe& selector) const
    {
        require(selector.serialize() == serialized && selector.geometry() == geometry &&
            selector.selected() == selected && selector.fill_region_revision() == revision &&
            selector.fill_region_topology_revision() == topology &&
            selector.seed_fill_selection_revision() == selection_revision,
            "read-only fill changed paint, geometry storage, selection flags or a revision");
    }
};

struct WorkspaceEvidence {
    std::string name, reason;
    bool success = false;
    uint64_t budget = 0u, source_nodes = 0u, selected_leaves = 0u, output_cells = 0u, visited_leaves = 0u;
    uint64_t peak = 0u, neighbors = 0u, bitmap = 0u, frontier = 0u, output_capacity = 0u;
    double call_ms = 0.;
    uint64_t required = 0u, previous_output = 0u, frontier_nodes = 0u;
    uint64_t validation_us = 0u, neighbor_build_us = 0u, selection_us = 0u, compaction_us = 0u, total_us = 0u;
    uint64_t seed_leaf_bytes = 0u, seed_resolution_us = 0u, failed_seed_index = UINT64_MAX;
    int failed_seed_source_facet = -1;
    std::string seed_failure_stage;
};
static std::vector<WorkspaceEvidence> evidence;

static bool invoke(const char* name, FillProbe& selector, const std::vector<Seed>& seeds,
    uint32_t target, float angle, uint64_t budget, size_t max_cells,
    std::vector<SurfacePaintCellKey>& out, FillReport& report, CaseMetrics& metrics,
    const TriangleSelector::ClippingPlane* clipping = nullptr, bool* clipping_api = nullptr)
{
    metrics.sample("before_production_fill");
    const auto started = std::chrono::steady_clock::now();
    bool api=false;
    const bool success = clipping ? GpuPaintTest::clipped_cells(selector,*clipping,api,seeds,target,angle,budget,max_cells,out,report) :
        selector.build_fill_region_cells(seeds,target,angle,budget,max_cells,out,report);
    if(clipping_api) *clipping_api=api;
    if(clipping) std::cout<<"ClippedFillCpuApi production_clipping_api="<<api<<" clipped_neighbor_rejections="
        <<GpuPaintTest::clipped_neighbor_rejections(report,0)<<'\n';
    const double elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - started).count();
    metrics.sample("after_production_fill");
    evidence.push_back({name, report.reason ? report.reason : "", success, budget, selector.nodes(),
        report.selected_leaves, report.output_cells, report.visited_leaves, report.peak_workspace_bytes,
        report.neighbor_bytes, report.bitmap_bytes, report.frontier_peak_bytes, report.output_capacity_bytes, elapsed});
    auto& item = evidence.back();
    item.required = report.required_workspace_bytes; item.previous_output = report.previous_output_bytes;
    item.frontier_nodes = report.frontier_peak_nodes; item.validation_us = report.validation_us;
    item.neighbor_build_us = report.neighbor_build_us; item.selection_us = report.selection_us;
    item.compaction_us = report.compaction_us; item.total_us = report.total_us;
    item.seed_leaf_bytes = report.seed_leaf_bytes; item.seed_resolution_us = report.seed_resolution_us;
    item.failed_seed_index = report.failed_seed_index; item.failed_seed_source_facet = report.failed_seed_source_facet;
    item.seed_failure_stage = report.seed_failure_stage ? report.seed_failure_stage : "";
    std::cout << "fill_workspace case=" << name << " success=" << success << " reason=" << evidence.back().reason
        << " source_nodes=" << selector.nodes() << " selected_leaves=" << report.selected_leaves
        << " output_cells=" << report.output_cells << " peak_workspace_bytes=" << report.peak_workspace_bytes
        << " output_capacity_bytes=" << report.output_capacity_bytes << " budget_bytes=" << budget
        << " seed_leaf_bytes=" << report.seed_leaf_bytes << " seed_resolution_us=" << report.seed_resolution_us
        << " failed_seed_index=" << report.failed_seed_index << " failed_seed_source_facet="
        << report.failed_seed_source_facet << " seed_failure_stage=" << item.seed_failure_stage
        << " call_ms=" << elapsed << '\n';
    if (success) {
        require(report.peak_workspace_bytes <= budget, "successful fill exceeded its workspace budget");
        require(report.seed_leaf_bytes >= seeds.size() * sizeof(int) &&
            report.seed_leaf_bytes <= report.peak_workspace_bytes &&
            report.peak_workspace_bytes >= report.seed_leaf_bytes + report.bitmap_bytes + report.previous_output_bytes,
            "successful seed cache actual capacity must be accounted in the admitted workspace peak");
        require(report.failed_seed_index == UINT64_MAX && report.failed_seed_source_facet == -1 &&
            item.seed_failure_stage == "none", "successful seed resolution retained a failure diagnostic");
    }
    return success;
}

static std::vector<uint8_t> bucket_reference(const TriangleMesh& mesh,
    const TriangleSelector::TriangleSplittingData& data, const std::vector<Seed>& seeds, float angle)
{
    FillProbe reference(mesh); reference.deserialize(data, false);
    std::vector<uint8_t> selected(reference.nodes(), 0u);
    for (const auto& seed : seeds) {
        reference.bucket_fill_select_triangles(seed.hit, seed.source_facet, {}, angle, true, true);
        const auto component = reference.selected();
        for (size_t i = 0; i < selected.size(); ++i) selected[i] |= component[i];
    }
    return selected;
}

static void compare_coverage(const FillProbe& selector, const std::vector<uint8_t>& expected,
    const std::vector<SurfacePaintCellKey>& cells, uint32_t target)
{
    require(expected.size() == selector.nodes(), "reference topology differs from the untouched production input");
    for (size_t i = 0u; i < cells.size(); ++i) {
        require(surface_paint_cell_key_is_valid(cells[i]) && cells[i].facet_id < selector.roots(), "invalid output key");
        for (size_t j = 0u; j < i; ++j)
            require(!surface_paint_cell_is_ancestor(cells[i], cells[j]) &&
                !surface_paint_cell_is_ancestor(cells[j], cells[i]), "duplicate or overlapping output subtrees");
    }
    std::vector<uint8_t> covered(cells.size(), 0u);
    selector.each_leaf([&](int node, const SurfacePaintCellKey& leaf) {
        unsigned hits = 0u;
        for (size_t i = 0u; i < cells.size(); ++i)
            if (surface_paint_cell_is_ancestor(cells[i], leaf)) { ++hits; covered[i] = 1u; }
        const bool should_change = expected[size_t(node)] && selector.state(node) != target;
        require(hits == unsigned(should_change), "logical output differs from original CPU bucket fill at a leaf");
    });
    require(std::all_of(covered.begin(), covered.end(), [](uint8_t value) { return value != 0u; }),
        "output contains a key that covers no real selector leaf");
}

static FillReport check(const char* name, const TriangleMesh& mesh, FillProbe& selector,
    const std::vector<Seed>& seeds, uint32_t target, float angle, CaseMetrics& metrics,
    uint64_t budget = uint64_t(64u) << 20u, size_t max_cells = 1u << 20u,
    std::vector<SurfacePaintCellKey>* saved = nullptr)
{
    const ImmutableState before(selector);
    const auto expected = bucket_reference(mesh, before.serialized, seeds, angle);
    metrics.sample("independent_bucket_reference_complete");
    std::vector<SurfacePaintCellKey> cells;
    FillReport report;
    require(invoke(name, selector, seeds, target, angle, budget, max_cells, cells, report, metrics),
        "production bounded fill rejected a valid canonical fixture");
    before.check(selector);
    require(report.output_cells == cells.size() && cells.size() <= max_cells, "final output count/limit mismatch");
    compare_coverage(selector, expected, cells, target);
    if (saved) *saved = std::move(cells);
    return report;
}

static void unsplit_angle_and_color_reference(CaseMetrics& metrics)
{
    const auto mesh = folded_mesh(); FillProbe selector(mesh);
    selector.mark_existing_selection();
    for (const float angle : {-1.f, 0.f, 30.f, 90.f, 180.f})
        check("unsplit_angle", mesh, selector, {selector.seed(0)}, 3u, angle, metrics);
    selector.set_facet(1, EnforcerBlockerType(2));
    check("different_color_blocks_edge", mesh, selector, {selector.seed(0)}, 3u, -1.f, metrics);
}

static void unequal_depth_across_source_facets(CaseMetrics& metrics)
{
    const auto mesh = folded_mesh(); FillProbe selector(mesh);
    selector.deserialize(trees({uniform(0u, 3u, 2u), uniform(1u, 1u, 2u), uniform(2u, 0u, 2u),
        uniform(3u, 0u, 2u)}), false);
    selector.mark_existing_selection();
    std::vector<SurfacePaintCellKey> cells;
    const auto report = check("unequal_depth_folded_connected", mesh, selector,
        {selector.seed(selector.first_leaf(0))}, 3u, -1.f, metrics, 64u << 20u, 3u, &cells);
    require(cells.size() == 3u && report.selected_leaves == 69u,
        "uniform connected trees must compress to three source roots, excluding the disconnected island");
    for (const auto& key : cells) require(key.level == 0u && key.facet_id < 3u, "full-root compaction lost exact addressing");
    check("unequal_depth_fold_angle_stops", mesh, selector, {selector.seed(selector.first_leaf(0))},
        3u, 30.f, metrics);
}

static void disconnected_islands_multiseed_and_background(CaseMetrics& metrics)
{
    const auto mesh = folded_mesh(); FillProbe selector(mesh);
    const auto colored = [](const SurfacePaintCellKey& key) {
        return key.child_path == 0u || key.child_path == 85u ? 2u : 0u;
    };
    selector.deserialize(trees({{0u, 4u, colored}}), false);
    std::vector<int> islands;
    selector.each_leaf([&](int node, const auto&) { if (selector.state(node) == 2u) islands.push_back(node); });
    require(islands.size() == 2u, "two differently located same-color island leaves");
    selector.mark_existing_selection();
    const auto single = check("first_same_color_island", mesh, selector, {selector.seed(islands[0])}, 3u, -1.f, metrics);
    require(single.selected_leaves == 1u, "same-color fill crossed a disconnected painted island");
    const auto both = check("two_seed_union", mesh, selector, {selector.seed(islands[0]), selector.seed(islands[1]),
        selector.seed(islands[0])}, 3u, -1.f, metrics);
    require(both.selected_leaves == 2u && both.output_cells == 2u, "multi-seed union duplicated or omitted an island");
    const auto background = check("large_background_subtree_compression", mesh, selector,
        {selector.seed(selector.first_leaf(0, 0))}, 4u, -1.f, metrics);
    require(background.output_cells < background.selected_leaves,
        "background fill emitted a key for every selected leaf instead of selected subtrees");
    check("erase_one_island", mesh, selector, {selector.seed(islands[0])}, 0u, -1.f, metrics);
}

static void actual_cone_split_background_and_colors(CaseMetrics& metrics)
{
    const auto mesh = gpu_paint_test_cone_single_color_mesh(); FillProbe selector(mesh);
    require(mesh.facets_count() == 720u, "reported cone geometry changed");
    selector.deserialize(trees({{1u, 3u, [](const auto& key) { return key.child_path == 0u ? 2u : 0u; }},
        uniform(3u, 2u, 2u), uniform(5u, 1u, 1u)}), false);
    selector.mark_existing_selection();
    check("cone_background_after_three_painted_roots", mesh, selector, {selector.seed(selector.first_leaf(7))},
        3u, -1.f, metrics);
    check("cone_painted_component", mesh, selector, {selector.seed(selector.first_leaf(3))}, 0u, -1.f, metrics);
}

static TriangleSelector::TriangleSplittingData one_deep_colored_cell(uint32_t facet,
    unsigned depth, SurfacePaintChild selected, SurfacePaintCellKey& key)
{
    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(int(facet), 0);
    data.used_states[0u] = data.used_states[2u] = true;
    key = surface_paint_root_cell_key(facet);
    const std::function<void(unsigned)> encode = [&](unsigned level) {
        if (level == depth) { nibble(data, 8u); return; }
        nibble(data, 3u);
        for (int physical = 3; physical >= 0; --physical) {
            if (physical == surface_paint_triangle_selector_child_index(selected)) {
                SurfacePaintCellKey child;
                require(surface_paint_child_cell_key(key, selected, child), "conditioned fixture logical child");
                key = child; encode(level + 1u);
            } else nibble(data, 0u);
        }
    };
    encode(0u);
    return data;
}

// Source-domain double cross products form an oracle independent of both the
// legacy float Gram test and the production selector's child lookup.
static Vec3d independent_source_barycentric(const TriangleMesh& mesh, int facet, const Vec3f& point)
{
    const auto& face = mesh.its.indices[size_t(facet)];
    const Vec3d a = mesh.its.vertices[face[0]].cast<double>();
    const Vec3d u = mesh.its.vertices[face[1]].cast<double>() - a;
    const Vec3d v = mesh.its.vertices[face[2]].cast<double>() - a;
    const Vec3d normal = u.cross(v);
    Eigen::Index drop = 0; normal.cwiseAbs().maxCoeff(&drop);
    const int x = (int(drop) + 1) % 3, y = (int(drop) + 2) % 3;
    const Vec3d offset = point.cast<double>() - a;
    const double denominator = u[x] * v[y] - u[y] * v[x];
    require(std::isfinite(denominator) && denominator != 0., "conditioned fixture source triangle is nondegenerate");
    const double b = (offset[x] * v[y] - offset[y] * v[x]) / denominator;
    const double c = (u[x] * offset[y] - u[y] * offset[x]) / denominator;
    return Vec3d(1. - b - c, b, c);
}

static void conditioned_cone_source_hits(CaseMetrics& metrics)
{
    for (unsigned variant = 0u; variant < 3u; ++variant) {
        auto mesh = gpu_paint_test_cone_single_color_mesh();
        constexpr int facet = 1;
        const auto& face = mesh.its.indices[facet];
        const unsigned depth = variant == 0u ? 8u : variant == 1u ? 16u : 12u;
        const auto corner = variant == 2u ? SurfacePaintChild::Corner0 : SurfacePaintChild::Corner1;
        if (variant == 1u) {
            const Vec3f translation = mesh.its.vertices[face[1]];
            for (auto& vertex : mesh.its.vertices) vertex -= translation;
        } else if (variant == 2u) {
            const Vec3f translation = mesh.bounding_box().center().cast<float>();
            for (auto& vertex : mesh.its.vertices) vertex -= translation;
        }
        SurfacePaintCellKey expected;
        const auto data = one_deep_colored_cell(facet, depth, corner, expected);
        FillProbe selector(mesh); selector.deserialize(data, true);
        selector.set_facet(719, EnforcerBlockerType(4));
        selector.mark_existing_selection();
        const ImmutableState before(selector);
        SurfacePaintDyadicTriangle triangle;
        require(surface_paint_cell_dyadic_triangle(expected, triangle), "conditioned fixture exact dyadic geometry");
        Vec3d ideal = Vec3d::Zero();
        for (const auto& vertex : triangle.vertices)
            for (int axis = 0; axis < 3; ++axis) ideal[axis] += double(vertex.numerator[size_t(axis)]);
        ideal /= 3. * double(uint64_t(1u) << triangle.level);
        Vec3d double_hit = Vec3d::Zero();
        for (int axis = 0; axis < 3; ++axis) double_hit += ideal[axis] * mesh.its.vertices[face[axis]].cast<double>();
        const Seed seed{double_hit.cast<float>(), facet};
        const Vec3d actual = independent_source_barycentric(mesh, facet, seed.hit);
        const int corner_index = int(corner);
        const double cell_width = std::ldexp(1., -int(depth));
        const double local0 = actual[(corner_index + 1) % 3] / cell_width;
        const double local1 = actual[(corner_index + 2) % 3] / cell_width;
        require(actual.allFinite() && local0 > .1 && local1 > .1 && local0 + local1 < .9,
            "rounded source hit must remain strictly inside the intended logical cell, away from child boundaries");
        EnforcerBlockerType state;
        require(selector.query_source_facet_state_at_barycentric(facet, actual.cast<float>(), state) && uint32_t(state) == 2u,
            "independent rounded source barycentric must address the yellow logical cell");
        std::cout << "ConditionedConeSourceHit variant=" << variant << " facets=720 source_facet=" << facet
            << " depth=" << depth << " logical_path=" << expected.child_path
            << " barycentric_error=" << (actual - ideal).cwiseAbs().maxCoeff()
            << " normalized_cell_margin=" << std::min({local0, local1, 1. - local0 - local1})
            << " legacy_world_leaf=" << selector.world_leaf(seed) << " source_state=" << uint32_t(state) << '\n';
        std::vector<SurfacePaintCellKey> cells; FillReport report;
        require(invoke("conditioned_cone_source_hit", selector, {seed}, 3u, -1.f, 16u << 20u, 4096u,
            cells, report, metrics),
            "CONDITIONED_SOURCE_SEED_RED: valid rounded source-facet hit must survive deep world-space refinement");
        require(report.selected_leaves == 1u && cells.size() == 1u && cells[0] == expected,
            "conditioned cone Fill must resolve precisely its independently addressed yellow cell");
        before.check(selector);
        for (uint32_t target : {2u, 0u}) {
            require(invoke("conditioned_noop_or_erase", selector, {seed}, target, -1.f, 16u << 20u, 4096u,
                cells, report, metrics), "conditioned source seed must also support no-op and erase");
            require(target == 2u ? cells.empty() : cells.size() == 1u && cells[0] == expected,
                "conditioned no-op/erase changed component addressing");
            before.check(selector);
        }
        const std::vector<SurfacePaintCellKey> sentinel{surface_paint_root_cell_key(17u)};
        cells = sentinel;
        require(!invoke("conditioned_outside_seed", selector, {{Vec3f::Constant(1000000.f), facet}}, 3u, -1.f,
            16u << 20u, 4096u, cells, report, metrics) && cells == sentinel,
            "out-of-source hit must still reject atomically rather than clamp to a colored component");
        require(report.failed_seed_index == 0u && report.failed_seed_source_facet == facet &&
            std::string(report.seed_failure_stage) == "source_bounds",
            "outside seed must identify its immutable input index, source facet and source-bounds failure");
        before.check(selector);
    }

    // AABB stores the double intersection distance as float before rebuilding
    // hit.position(). Its legal source hit may therefore lie many position
    // ULPs off the source plane. Preserve the old orthogonal-projection rule.
    indexed_triangle_set triangles;
    triangles.vertices = {{0.f,0.f,0.f}, {2.f,0.f,1.f}, {0.f,2.f,.5f}};
    triangles.indices = {{0,1,2}};
    const TriangleMesh mesh(triangles); AABBMesh raycaster(mesh, true);
    const Vec3d a = triangles.vertices[0].cast<double>();
    const Vec3d u = triangles.vertices[1].cast<double>() - a;
    const Vec3d v = triangles.vertices[2].cast<double>() - a;
    const Vec3d normal = u.cross(v).normalized();
    const Vec3d desired_bary(.25, .500001, .249999);
    const Vec3d desired = a + desired_bary.y() * u + desired_bary.z() * v;
    const auto hit = raycaster.query_ray_hit(desired + normal * 1000.00001, -normal);
    require(hit.is_hit() && hit.face() == 0, "real AABB off-plane source-hit witness");
    const Seed seed{hit.position().cast<float>(), hit.face()};
    const Vec3d offset = seed.hit.cast<double>() - a;
    const double d00 = u.dot(u), d01 = u.dot(v), d11 = v.dot(v), determinant = d00 * d11 - d01 * d01;
    const double b = (d11 * offset.dot(u) - d01 * offset.dot(v)) / determinant;
    const double c = (d00 * offset.dot(v) - d01 * offset.dot(u)) / determinant;
    const Vec3d orthogonal_bary(1. - b - c, b, c);
    const Vec3d drop_axis_bary = independent_source_barycentric(mesh, 0, seed.hit);
    require(std::abs(offset.dot(normal)) > 1.e-6 && orthogonal_bary.y() > .5 && drop_axis_bary.y() < .5,
        "AABB float-distance witness must distinguish orthogonal projection from dropped-coordinate projection");
    SurfacePaintCellKey expected;
    FillProbe selector(mesh);
    selector.deserialize(one_deep_colored_cell(0u, 1u, SurfacePaintChild::Corner1, expected), true);
    const ImmutableState before(selector);
    EnforcerBlockerType projected_state, dropped_state;
    require(selector.query_source_facet_state_at_barycentric(0, orthogonal_bary.cast<float>(), projected_state) &&
        uint32_t(projected_state) == 2u &&
        selector.query_source_facet_state_at_barycentric(0, drop_axis_bary.cast<float>(), dropped_state) &&
        uint32_t(dropped_state) == 0u, "independent projection witness must address different original paint leaves");
    std::cout << "AabbRoundedSourceHit source_facet=" << hit.face() << " stored_distance=" << hit.distance()
        << " normal_residual=" << offset.dot(normal) << " orthogonal_bary=" << orthogonal_bary.transpose()
        << " dropped_axis_bary=" << drop_axis_bary.transpose() << " expected_state=2 dropped_state=0\n";
    std::vector<SurfacePaintCellKey> cells; FillReport report;
    require(invoke("aabb_float_distance_orthogonal_source_hit", selector, {seed}, 3u, -1.f, 16u << 20u,
        4096u, cells, report, metrics) && report.selected_leaves == 1u && cells.size() == 1u && cells[0] == expected,
        "rounded AABB source hit must use orthogonal source-plane projection without a new plane-distance gate");
    before.check(selector);

    // New source-boundary policy: the envelope comes from captured binary32
    // coordinates, but its barycentric correction is capped below one quarter
    // of the finest logical cell. Derive these fixtures from axis-aligned
    // source equations rather than from the production report/tolerance.
    const float edge = 150.f;
    const float one_ulp_outside = std::nextafter(edge, -std::numeric_limits<float>::infinity());
    const double hit_ulp = double(edge) - double(one_ulp_outside);
    constexpr double correction_cap = 1. / (4. * double(uint64_t{1u} << kSurfacePaintMaxLevel));
    for (unsigned variant = 0u; variant < 3u; ++variant) {
        const float width = variant == 1u ? .0625f : 20.f;
        float x = edge;
        const unsigned outside_ulps = variant == 2u ? 8u : 1u;
        for (unsigned i = 0u; i < outside_ulps; ++i)
            x = std::nextafter(x, -std::numeric_limits<float>::infinity());
        const Seed boundary_seed{Vec3f(x, edge + width * .25f, 0.f), 0};
        const double negative_bary = (double(edge) - double(x)) / double(width);
        const double two_ulp_envelope = 2. * hit_ulp / double(width);
        const bool expected_accept = variant == 0u;
        require(expected_accept ? negative_bary < two_ulp_envelope && negative_bary < correction_cap :
            variant == 1u ? negative_bary > correction_cap : negative_bary > two_ulp_envelope,
            "independent source-boundary fixture must separate hit-ULP envelope from finest-grid correction cap");
        indexed_triangle_set source;
        source.vertices = {{edge,edge,0.f}, {edge + width,edge,0.f}, {edge,edge + width,0.f}};
        source.indices = {{0,1,2}};
        const TriangleMesh boundary_mesh(source); FillProbe boundary_selector(boundary_mesh);
        boundary_selector.set_facet(0, EnforcerBlockerType(2));
        boundary_selector.mark_existing_selection(); const ImmutableState boundary_before(boundary_selector);
        const auto sentinel = std::vector<SurfacePaintCellKey>{surface_paint_root_cell_key(17u)};
        auto boundary_cells = sentinel; FillReport boundary_report;
        const bool accepted = invoke(expected_accept ? "boundary_one_hit_ulp_inside_envelope_and_cap" :
            variant == 1u ? "boundary_one_hit_ulp_exceeds_finest_grid_cap" : "boundary_eight_hit_ulps_exceed_envelope",
            boundary_selector, {boundary_seed}, 3u, -1.f, 16u << 20u, 4096u,
            boundary_cells, boundary_report, metrics);
        require(accepted == expected_accept, "source-boundary correction violated independent ULP/cap policy");
        if (expected_accept)
            require(boundary_cells.size() == 1u && boundary_cells[0] == surface_paint_root_cell_key(0u) &&
                boundary_report.selected_leaves == 1u,
                "admitted one-ULP source-edge hit must clamp to its original yellow root only");
        else
            require(boundary_cells == sentinel && std::string(boundary_report.reason) == "invalid_seed" &&
                boundary_report.failed_seed_index == 0u && boundary_report.failed_seed_source_facet == 0 &&
                std::string(boundary_report.seed_failure_stage) == "source_bounds" && boundary_report.neighbor_bytes == 0u,
                "source-boundary rejection must identify its original click and preserve caller output before flood allocation");
        boundary_before.check(boundary_selector);
        std::cout << "SourceBoundaryPolicy variant=" << variant << " source_width=" << width
            << " captured_hit_ulps_outside=" << outside_ulps << " hit_ulp=" << hit_ulp
            << " negative_source_barycentric=" << negative_bary << " two_hit_ulp_envelope=" << two_ulp_envelope
            << " finest_grid_correction_cap=" << correction_cap << " expected_accept=" << expected_accept
            << " accepted=" << accepted << " readonly_and_output_atomic=1\n";
    }
}

static void target_noop_and_zero_output_limit(CaseMetrics& metrics)
{
    const auto mesh = folded_mesh(); FillProbe selector(mesh);
    selector.deserialize(trees({uniform(0u, 3u, 2u), uniform(1u, 1u, 2u), uniform(2u, 0u, 2u)}), false);
    selector.mark_existing_selection();
    const auto noop = check("target_matches_component_noop", mesh, selector,
        {selector.seed(selector.first_leaf(0))}, 2u, -1.f, metrics, 64u << 20u, 0u);
    require(noop.output_cells == 0u, "same target must need no output cells");
    const ImmutableState before(selector);
    const std::vector<SurfacePaintCellKey> sentinel{surface_paint_root_cell_key(123u)};
    auto cells = sentinel; FillReport report;
    require(!invoke("zero_output_limit_nonnoop", selector, {selector.seed(selector.first_leaf(0))},
        3u, -1.f, 64u << 20u, 0u, cells, report, metrics) && cells == sentinel,
        "zero output limit admitted a real edit or changed the caller output");
    before.check(selector);
}

static void invalid_inputs_are_atomic(CaseMetrics& metrics)
{
    const auto mesh = folded_mesh(); FillProbe selector(mesh); selector.mark_existing_selection();
    const ImmutableState before(selector);
    const std::vector<SurfacePaintCellKey> sentinel{surface_paint_root_cell_key(123u)};
    const auto reject = [&](const std::vector<Seed>& seeds, uint32_t target, float angle) {
        auto cells = sentinel; FillReport report;
        require(!invoke("invalid_input", selector, seeds, target, angle, 16u << 20u, 4096u,
            cells, report, metrics) && cells == sentinel, "invalid input was accepted or partially changed output");
        before.check(selector);
    };
    auto seed = selector.seed(0);
    reject({seed}, UINT32_MAX, -1.f);
    reject({seed}, 3u, std::numeric_limits<float>::quiet_NaN());
    seed.source_facet = -1; reject({seed}, 3u, -1.f);
    seed.source_facet = int(selector.roots()); reject({seed}, 3u, -1.f);
    seed = selector.seed(0); seed.hit.x() = std::numeric_limits<float>::infinity(); reject({seed}, 3u, -1.f);
    reject({selector.seed(0), seed}, 3u, -1.f);
    reject({}, 3u, -1.f);
}

static void exact_workspace_budget_is_atomic(CaseMetrics& metrics)
{
    const auto mesh = folded_mesh(); FillProbe selector(mesh);
    selector.deserialize(trees({{0u, 4u, [](const auto& key) { return key.child_path == 0u ? 2u : 0u; }},
        uniform(1u, 2u, 0u)}), false);
    selector.mark_existing_selection();
    const auto seeds = std::vector<Seed>{selector.seed(selector.first_leaf(0, 0))};
    std::vector<SurfacePaintCellKey> expected;
    check("workspace_generous", mesh, selector, seeds, 3u, -1.f, metrics,
        16u << 20u, 4096u, &expected);
    const ImmutableState before(selector);
    const std::vector<SurfacePaintCellKey> sentinel{surface_paint_root_cell_key(123u)};
    auto admitted = sentinel; FillReport baseline;
    require(invoke("workspace_generous_with_existing_output", selector, seeds, 3u, -1.f,
        16u << 20u, 4096u, admitted, baseline, metrics) && admitted == expected &&
        baseline.peak_workspace_bytes > 1u, "workspace report omitted existing output plus real scratch");
    before.check(selector);
    for (const uint64_t budget : {uint64_t(1u), baseline.peak_workspace_bytes - 1u}) {
        auto out = sentinel; FillReport report;
        require(!invoke("workspace_reject_below_exact_peak", selector, seeds, 3u, -1.f, budget,
            4096u, out, report, metrics) && out == sentinel, "undersized budget partially published region cells");
        before.check(selector);
    }
    auto exact = sentinel; FillReport report;
    require(invoke("workspace_exact_fit", selector, seeds, 3u, -1.f, baseline.peak_workspace_bytes,
        4096u, exact, report, metrics) && exact == expected, "exact workspace budget rejected or changed the result");
    before.check(selector);
}

static void legacy_split_selects_without_mutating(CaseMetrics& metrics)
{
    const auto mesh = folded_mesh(); FillProbe selector(mesh);
    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(0, 0);
    nibble(data, 1u); nibble(data, 8u); nibble(data, 4u);
    data.used_states[1] = true; data.used_states[2] = true;
    selector.deserialize(data, false); selector.mark_existing_selection();
    const ImmutableState before(selector);
    const auto sentinel = std::vector<SurfacePaintCellKey>{surface_paint_root_cell_key(123u)};
    auto out = sentinel; FillReport report;
    SurfacePaintCellKey child;
    require(surface_paint_child_cell_key(surface_paint_root_cell_key(0), SurfacePaintChild::Corner0, child),
        "adaptive child address");
    require(invoke("one_edge_legacy_split", selector, {selector.seed(selector.first_leaf(0, 1))},
        3u, -1.f, 16u << 20u, 4096u, out, report, metrics) && out == std::vector<SurfacePaintCellKey>{child},
        "one-edge selector did not return its native child");
    before.check(selector);
}

// Single-triangle painting must address the existing leaf without scanning or
// changing the full selector. Integer dyadic geometry supplies expected hits.
static void readonly_single_cell_hit_query(CaseMetrics& metrics)
{
    const auto mesh = one_triangle();
    for (const unsigned depth : {0u, 3u, unsigned(kSurfacePaintMaxLevel)}) {
        for (uint8_t child = 0u; child < 4u; ++child) {
            SurfacePaintCellKey expected;
            const auto data = one_deep_colored_cell(0u, depth, SurfacePaintChild(child), expected);
            FillProbe selector(mesh); selector.deserialize(data, false);
            selector.mark_existing_selection();
            const ImmutableState before(selector);
            SurfacePaintDyadicTriangle triangle;
            require(surface_paint_cell_dyadic_triangle(expected, triangle), "single-cell dyadic fixture");
            Vec3d bary = Vec3d::Zero();
            for (const auto& vertex : triangle.vertices)
                for (size_t axis = 0u; axis < 3u; ++axis)
                    bary[int(axis)] += double(vertex.numerator[axis]);
            bary /= 3. * double(uint64_t{1u} << triangle.level);
            Vec3d position = Vec3d::Zero();
            for (int axis = 0; axis < 3; ++axis)
                position += bary[axis] * mesh.its.vertices[mesh.its.indices[0][axis]].cast<double>();
            SurfacePaintCellKey actual = surface_paint_root_cell_key(99u);
            EnforcerBlockerType state = EnforcerBlockerType(4);
            const char* failure = nullptr;
            const auto started = std::chrono::steady_clock::now();
            {
                SurfacePaintHostMemoryScope scope(0u);
                require(selector.query_surface_paint_cell_at_hit({position.cast<float>(), 0}, actual, state, failure) &&
                    actual == expected && uint32_t(state) == 2u && std::string(failure) == "none",
                    "single-cell query must return the current leaf for each canonical child at maximum depth");
                require(scope.valid && scope.used_bytes == 0u && scope.peak_bytes == 0u && scope.rejected_bytes == 0u,
                    "single-cell query allocated accounted host workspace");
            }
            std::cout << "single_cell_hit depth=" << depth << " child=" << unsigned(child)
                << " source_nodes=" << selector.nodes() << " workspace_bytes=0 query_ms="
                << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count() << '\n';
            before.check(selector);
            const auto reject = [&](const Seed& seed, const char* stage) {
                const auto sentinel = surface_paint_root_cell_key(99u);
                actual = sentinel; state = EnforcerBlockerType(4);
                require(!selector.query_surface_paint_cell_at_hit(seed, actual, state, failure) &&
                    actual == sentinel && uint32_t(state) == 4u && std::string(failure) == stage,
                    "invalid single-cell input changed either output or lost its failure stage");
                before.check(selector);
            };
            reject({position.cast<float>(), -1}, "source_facet");
            reject({position.cast<float>(), 1}, "source_facet");
            reject({Vec3f::Constant(std::numeric_limits<float>::quiet_NaN()), 0}, "input_hit");
            reject({Vec3f::Constant(1000000.f), 0}, "source_bounds");
        }
    }
    // A deferred source remains deferred; the query cannot materialize a large
    // compatibility projection just to resolve a pointer event.
    SurfacePaintCellKey expected;
    const auto data = one_deep_colored_cell(0u, 3u, SurfacePaintChild::Corner0, expected);
    FillProbe deferred(mesh);
    require(deferred.defer_deserialize(data), "deferred single-cell fixture");
    const auto geometry = deferred.geometry();
    const auto revision = deferred.fill_region_revision();
    auto actual = surface_paint_root_cell_key(99u);
    EnforcerBlockerType state = EnforcerBlockerType(4); const char* failure = nullptr;
    require(!deferred.query_surface_paint_cell_at_hit({Vec3f(1,1,0), 0}, actual, state, failure) &&
        actual == surface_paint_root_cell_key(99u) && uint32_t(state) == 4u &&
        std::string(failure) == "deferred_selector" && deferred.has_deferred_state() &&
        deferred.geometry() == geometry && deferred.fill_region_revision() == revision,
        "deferred single-cell query changed output or materialized source state");
    TriangleSelector::TriangleSplittingData legacy;
    legacy.triangles_to_split.emplace_back(0, 0);
    nibble(legacy, 1u); nibble(legacy, 8u); nibble(legacy, 4u);
    legacy.used_states[1] = legacy.used_states[2] = true;
    FillProbe adaptive(mesh); adaptive.deserialize(legacy, false);
    const ImmutableState before(adaptive);
    for (int index = 0; index < 2; ++index) {
        require(surface_paint_child_cell_key(surface_paint_root_cell_key(0), SurfacePaintChild(index), expected),
            "adaptive leaf key");
        require(adaptive.query_surface_paint_cell_at_hit(adaptive.seed(adaptive.first_leaf(0, index + 1)), actual, state, failure) &&
            actual == expected && int(state) == index + 1, "native bisection leaf hit returned the wrong address");
    }
    before.check(adaptive);
    metrics.sample("readonly_single_cell_inputs_and_current_leaf_verified");
}

static void million_leaf_uniform_tree_uses_one_output_cell(CaseMetrics& metrics)
{
    const auto mesh = one_triangle(); FillProbe selector(mesh);
    selector.deserialize(trees({uniform(0u, 10u, 1u)}), false);
    require(selector.nodes() == 1'398'101u, "stress fixture must contain the complete million-leaf dyadic tree");
    selector.mark_existing_selection(); metrics.sample("million_leaf_source_materialized");
    {
        const ImmutableState before(selector);
        const int leaf = selector.first_leaf(0);
        SurfacePaintCellKey expected;
        selector.each_leaf([&](int node, const SurfacePaintCellKey& key) { if (node == leaf) expected = key; });
        SurfacePaintCellKey actual; EnforcerBlockerType state; const char* failure = nullptr;
        const auto started = std::chrono::steady_clock::now();
        {
            SurfacePaintHostMemoryScope scope(0u);
            require(selector.query_surface_paint_cell_at_hit(selector.seed(leaf), actual, state, failure) &&
                actual == expected && actual.level == 10u && uint32_t(state) == 1u &&
                scope.valid && scope.peak_bytes == 0u && scope.rejected_bytes == 0u,
                "million-leaf single-triangle lookup must return a leaf, not the uniform original root");
        }
        std::cout << "single_cell_hit source_nodes=" << selector.nodes() << " depth=10 workspace_bytes=0 query_ms="
            << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count() << '\n';
        before.check(selector);
    }
    {
        const ImmutableState before(selector);
        TriangleSelector::FillRegionGraph old_graph;
        metrics.sample("before_old_full_csr_budget_witness");
        require(!selector.build_fill_region_graph(-1.f, false, 64u << 20u, old_graph, true) &&
            old_graph.facets.empty(),
            "old full-leaf CSR must reproduce budget rejection under the same 64 MiB workspace cap");
        metrics.sample("old_full_csr_rejected_same_workspace_cap");
        before.check(selector);
    }
    std::vector<SurfacePaintCellKey> cells;
    const auto report = check("million_leaves_one_output_key", mesh, selector,
        {{selector.center(0), 0}}, 2u, -1.f, metrics, 64u << 20u, 1u, &cells);
    require(report.selected_leaves == 1'048'576u && cells.size() == 1u &&
        cells.front() == surface_paint_root_cell_key(0u), "large uniform selected subtree did not collapse to its root");
    require(report.output_capacity_bytes <= 8u * sizeof(SurfacePaintCellKey) &&
        report.bitmap_bytes <= selector.nodes(),
        "streaming compaction allocated leaf-sized output or unbounded per-node selection storage");
    metrics.sample("million_leaf_reference_and_bounded_fill_verified");
}


static std::vector<uint8_t> clipped_bucket_reference(const TriangleMesh& mesh,
    const TriangleSelector::TriangleSplittingData& data,const std::vector<Seed>& seeds,float angle,
    const TriangleSelector::ClippingPlane& clip)
{
    FillProbe oracle(mesh);oracle.deserialize(data,false);
    std::vector<uint8_t> selected(oracle.nodes(),0u);
    for(const auto& seed:seeds){
        oracle.TriangleSelector::bucket_fill_select_triangles(seed.hit,seed.source_facet,clip,angle,true,true);
        const auto component=oracle.selected();for(size_t i=0;i<selected.size();++i)selected[i]|=component[i];
    }
    return selected;
}
static void clipped_readonly_directed_contract(CaseMetrics& metrics)
{
    const auto mesh=folded_mesh();FillProbe selector(mesh);selector.mark_existing_selection();
    const TriangleSelector::ClippingPlane crossing({1.f,0.f,0.f,1.5f});
    const auto verify=[&](const char* name,FillProbe& input,const std::vector<Seed>& seeds,
        const TriangleSelector::ClippingPlane& clip,float angle=-1.f){
        const ImmutableState before(input);
        const auto expected=clipped_bucket_reference(mesh,before.serialized,seeds,angle,clip);
        std::vector<SurfacePaintCellKey> cells;FillReport report;bool api=false;
        require(invoke(name,input,seeds,3u,angle,64u<<20u,1u<<20u,cells,report,metrics,&clip,&api),
            "valid clipped connected selection must use bounded production query");before.check(input);
        if(!api){
            const auto unclipped=bucket_reference(mesh,before.serialized,seeds,angle);
            compare_coverage(input,unclipped,cells,3u);
            if(expected!=unclipped)require(false,"CLIPPED_FILL_CONTEXT_RED: old production cells match unclipped traversal but differ from original clipped bucket oracle");
        }
        compare_coverage(input,expected,cells,3u);
        return expected;
    };
    const auto seed=selector.seed(0);
    require(!crossing.is_mesh_point_clipped(seed.hit)&&selector.clipped(0,crossing),
        "legal visible source hit must retain the original partially clipped seed-leaf exception");
    const auto first=verify("clipped_seed_exception_and_hidden_bridge",selector,{seed},crossing);
    require(first[0] && !first[1] && !first[2],"one clipped intermediate neighbor must block traversal beyond it");
    const TriangleSelector::ClippingPlane equality({1.f,0.f,0.f,2.f});
    const auto on_plane=verify("clipping_plane_vertex_equality",selector,{seed},equality);
    require(on_plane[0]&&on_plane[1]&&on_plane[2],"vertices exactly on the clip plane remain eligible");
    verify("clipping_edge_angle",selector,{seed},equality,30.f);
    verify("clipping_nonunit_normal",selector,{seed},TriangleSelector::ClippingPlane({2.f,0.f,0.f,3.f}));
    verify("clipping_negative_normal",selector,{seed},TriangleSelector::ClippingPlane({-1.f,0.f,0.f,-.5f}));
    const auto multi=verify("clipped_multiseed_directed_union",selector,{seed,selector.seed(1),seed},crossing);
    require(multi[0]&&multi[1]&&!multi[2],"each explicit seed is allowed once, clipped neighbors cannot become a bridge");
    verify("inactive_clipping_sentinel",selector,{seed},TriangleSelector::ClippingPlane{});
    FillProbe refined(mesh);refined.deserialize(trees({uniform(0u,3u,2u),uniform(1u,2u,2u),uniform(2u,0u,2u)}),false);
    refined.mark_existing_selection();int visible=-1;size_t total_visible=0u;
    refined.each_leaf([&](int node,const SurfacePaintCellKey&){if(!refined.clipped(node,crossing)){
        ++total_visible;if(visible<0&&refined.seed(node).source_facet==0)visible=node;}});
    require(visible>=0&&refined.clipped(0,crossing)&&total_visible>1u,
        "crossing source root must retain fully visible refined children");
    const auto refined_selected=verify("clipped_refined_visible_children",refined,{refined.seed(visible)},crossing);
    require(std::count(refined_selected.begin(),refined_selected.end(),uint8_t(1u))>1,
        "refined children must be clipped individually rather than dropping their original source root");
    {
        const ImmutableState before(refined);std::vector<SurfacePaintCellKey> cells{surface_paint_root_cell_key(3u)};
        FillReport report;bool api=false;
        require(invoke("clipped_target_noop",refined,{refined.seed(visible)},2u,-1.f,64u<<20u,1u<<20u,cells,report,metrics,&crossing,&api)&&cells.empty(),
            "same-target clipped fill must remain a history-free selection noop");before.check(refined);
        cells={surface_paint_root_cell_key(3u)};const auto sentinel=cells;
        require(!invoke("clipped_tiny_budget_atomic",refined,{refined.seed(visible)},3u,-1.f,1u,1u<<20u,cells,report,metrics,&crossing,&api)&&cells==sentinel,
            "clipped workspace failure must preserve the prior output");before.check(refined);
        auto invalid=crossing;invalid.normal.x()=std::numeric_limits<float>::quiet_NaN();
        require(!invoke("clipped_nonfinite_plane_atomic",refined,{refined.seed(visible)},3u,-1.f,64u<<20u,1u<<20u,cells,report,metrics,&invalid,&api)&&
            cells==sentinel&&std::string(report.reason)=="invalid_clipping_plane","active nonfinite plane must reject atomically");before.check(refined);
    }
    metrics.sample("clipped_directed_contract_reference_and_readonly_verified");
}

static void write_workspace(const std::filesystem::path& path)
{
    std::ofstream out(path, std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write fill workspace evidence");
    out << "{\"schema_version\":1,\"scope\":\"Production CPU selection workspace and final logical cells; "
        "source/reference fixtures excluded; no GL, GPU timing or VRAM measurement\",\"operations\":[";
    for (size_t i = 0u; i < evidence.size(); ++i) {
        const auto& item = evidence[i]; if (i) out << ',';
        out << "{\"name\":"; GpuPaintTest::json_string(out, item.name);
        out << ",\"reason\":"; GpuPaintTest::json_string(out, item.reason);
        out << ",\"success\":" << (item.success ? "true" : "false") << ",\"call_ms\":" << item.call_ms
            << ",\"host_byte_budget\":" << item.budget << ",\"source_nodes\":" << item.source_nodes
            << ",\"selected_leaves\":" << item.selected_leaves << ",\"visited_leaves\":" << item.visited_leaves
            << ",\"output_cells\":" << item.output_cells << ",\"peak_workspace_bytes\":" << item.peak
            << ",\"neighbor_bytes\":" << item.neighbors << ",\"bitmap_bytes\":" << item.bitmap
            << ",\"frontier_peak_bytes\":" << item.frontier << ",\"output_capacity_bytes\":" << item.output_capacity
            << ",\"required_workspace_bytes\":" << item.required << ",\"previous_output_bytes\":" << item.previous_output
            << ",\"frontier_peak_nodes\":" << item.frontier_nodes << ",\"validation_us\":" << item.validation_us
            << ",\"neighbor_build_us\":" << item.neighbor_build_us << ",\"selection_us\":" << item.selection_us
            << ",\"compaction_us\":" << item.compaction_us << ",\"total_us\":" << item.total_us
            << ",\"seed_leaf_bytes\":" << item.seed_leaf_bytes << ",\"seed_resolution_us\":" << item.seed_resolution_us
            << ",\"failed_seed_index\":" << item.failed_seed_index
            << ",\"failed_seed_source_facet\":" << item.failed_seed_source_facet << ",\"seed_failure_stage\":";
        GpuPaintTest::json_string(out, item.seed_failure_stage); out << '}';
    }
    out << "]}\n";
    if (!out) throw std::runtime_error("failed to write fill workspace evidence");
}

int main(int argc, char** argv)
{
    std::filesystem::path output = "gpu_paint_connected_fill_cells_metrics.json";
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--metrics" && i + 1 < argc) output = argv[++i];
        else { std::cerr << "Usage: gpu_paint_connected_fill_cells_tests [--metrics output.json]\n"; return 1; }
    }
    GpuPaintTest::RegressionMetrics report("gpu_paint_connected_fill_cells",
        "Production bounded read-only logical fill cells versus the original CPU bucket fill at every leaf, "
        "including reported 720-face cone and a 1.398M-node uniform tree; OS process counters at checkpoints; "
        "no wx, GL, actual 3MF importer or GPU-memory measurement");
    report.run("unsplit_angle_and_different_color_reference", unsplit_angle_and_color_reference);
    report.run("red_split_unequal_depth_cross_source_neighbors", unequal_depth_across_source_facets);
    report.run("disconnected_same_color_islands_multiseed_background_and_erase", disconnected_islands_multiseed_and_background);
    report.run("reported_cone_after_three_split_painted_roots", actual_cone_split_background_and_colors);
    report.run("conditioned_cone_source_hit_deep_cells_and_atomic_limits", conditioned_cone_source_hits);
    report.run("target_noop_and_final_output_limit", target_noop_and_zero_output_limit);
    report.run("illegal_seeds_target_and_angle_are_atomic", invalid_inputs_are_atomic);
    report.run("tiny_rejection_and_exact_workspace_budget", exact_workspace_budget_is_atomic);
    report.run("legacy_one_edge_split_selects_without_mutation", legacy_split_selects_without_mutating);
    report.run("readonly_single_triangle_hit_is_current_leaf_and_atomic", readonly_single_cell_hit_query);
    report.run("million_leaf_uniform_tree_compresses_with_bounded_workspace", million_leaf_uniform_tree_uses_one_output_cell);
    report.run("clipped_leaf_directed_seed_and_neighbor_contract", clipped_readonly_directed_contract);
    try {
        report.write(output);
        write_workspace(output.parent_path() / (output.stem().string() + "_workspace.json"));
    } catch (const std::exception& error) { std::cerr << "FAIL metrics: " << error.what() << '\n'; return 1; }
    std::cout << "Metrics: " << output.string() << '\n';
    return report.passed() ? 0 : 1;
}
