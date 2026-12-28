#include "libslic3r/TriangleSelector.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
using namespace Slic3r;
static void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
struct Selector : TriangleSelector {
    using TriangleSelector::TriangleSelector;
    size_t allocated_triangles() const { return m_triangles.size(); }
    size_t allocated_vertices() const { return m_vertices.size(); }
    float edge_limit_squared() const { return m_edge_limit_sqr; }
    size_t triangle_capacity() const { return m_triangles.capacity(); }
    size_t vertex_capacity() const { return m_vertices.capacity(); }
    bool no_mutable_source_storage() const {
        return m_triangles.empty() && m_vertices.empty() &&
            m_triangles.capacity() == 0u && m_vertices.capacity() == 0u;
    }
    std::unique_ptr<TriangleSelector> unfinished_isolated_candidate() const {
        return make_isolated_geometry_selector();
    }
};
struct SharedGeometryPatch : Slic3r::GUI::TriangleSelectorPatch {
    using TriangleSelectorPatch::TriangleSelectorPatch;
    const void* neighbors_owner() const { return m_neighbors_owner.get(); }
    const void* normals_owner() const { return m_face_normals_owner.get(); }
    bool empty_mutable_storage() const { return m_triangles.capacity() == 0u && m_vertices.capacity() == 0u; }
    bool normals_valid() const { return !m_face_normals.empty() && m_face_normals.front().allFinite(); }
};
static void check_shared_conversion_geometry(const TriangleMesh& mesh,
    const TriangleSelector::TriangleSplittingData& original,
    const TriangleSelector::TriangleSplittingData& converted)
{
    using Mode = TriangleSelector::SourceGeometryMode;
    auto source = std::make_unique<SharedGeometryPatch>(mesh, std::vector<ColorRGBA>(64), 0.2f, Mode::DeferredGpuEntry);
    const auto empty = source->serialize();
    require(source->defer_deserialize(original), "shared conversion source annotation");
    SharedGeometryPatch candidate(*source, source->gpu_paint_palette(), Mode::DeferredGpuEntry);
    require(candidate.neighbors_owner() == source->neighbors_owner() && candidate.normals_owner() == source->normals_owner() &&
        candidate.source_geometry_deferred() && candidate.empty_mutable_storage() && candidate.serialize() == empty,
        "conversion candidate must share both immutable owners without rebuilding tables or copying mutable paint");
    require(candidate.defer_deserialize(converted) && candidate.serialize() == converted && source->serialize() == original &&
        candidate.empty_mutable_storage(), "converted annotation must remain detached from original paint");
    const auto* neighbors = candidate.neighbors_owner();
    const auto* normals = candidate.normals_owner();
    source.reset();
    require(candidate.neighbors_owner() == neighbors && candidate.normals_owner() == normals && candidate.normals_valid() &&
        candidate.get_neighbors().size() == mesh.facets_count() && candidate.serialize() == converted,
        "adopted conversion must retain immutable geometry after the original selector retires");
}

// Opt-in GPU entry is a different representation from the older deferred
// split payload on an eagerly constructed CPU selector. Preserve every test
// below for that original public-constructor behavior.
static void check_optin_source_geometry_contract(const TriangleMesh& mesh,
    const TriangleSelector::TriangleSplittingData& data,
    const TriangleSelector::TriangleSplittingData& edited)
{
    using Mode = TriangleSelector::SourceGeometryMode;
    Selector cpu(mesh);
    require(!cpu.source_geometry_deferred() &&
        cpu.allocated_triangles() == mesh.its.indices.size() &&
        cpu.allocated_vertices() == mesh.its.vertices.size() &&
        cpu.triangle_capacity() >= mesh.its.indices.size() &&
        cpu.vertex_capacity() >= mesh.its.vertices.size(),
        "default CPU constructor must retain eager mutable source geometry");
    const auto empty = cpu.serialize();
    Selector entry(mesh, 0.6f, Mode::DeferredGpuEntry);
    require(entry.source_geometry_deferred() && entry.no_mutable_source_storage() &&
        !entry.has_deferred_state() && entry.serialize() == empty,
        "opt-in entry must allocate zero source-vector capacity and serialize the canonical empty value");
    require(entry.defer_deserialize(data) && entry.source_geometry_deferred() &&
        entry.has_deferred_state() && entry.no_mutable_source_storage() && entry.serialize() == data,
        "valid painted GPU entry must retain exact wire without constructor or defer-reset source allocations");
    const auto revision = entry.fill_region_revision();
    const auto topology = entry.fill_region_topology_revision();
    const auto selection = entry.seed_fill_selection_revision();
    const auto unchanged = [&]() {
        require(entry.source_geometry_deferred() && entry.no_mutable_source_storage() &&
            entry.has_deferred_state() && entry.serialize() == data &&
            entry.fill_region_revision() == revision && entry.fill_region_topology_revision() == topology &&
            entry.seed_fill_selection_revision() == selection,
            "rejected lazy entry access/import must preserve exact wire, zero storage and all generations");
    };
    auto invalid = data; invalid.bitstream.pop_back();
    require(!entry.defer_deserialize(invalid), "lazy entry accepted truncated wire"); unchanged();
    invalid = data; invalid.used_states[22] = false;
    require(!entry.defer_deserialize(invalid), "lazy entry accepted inconsistent used states"); unchanged();
    invalid = data; invalid.triangles_to_split.back().bitstream_start_idx = 0;
    require(!entry.defer_deserialize(invalid), "lazy entry accepted overlapping root streams"); unchanged();
    require(!entry.defer_deserialize(data, EnforcerBlockerType(2)),
        "lazy entry bypassed current material-state limit"); unchanged();
    const auto denied_cpu_access = [&](auto&& operation) {
        bool rejected = false;
        try { operation(); } catch (const std::logic_error&) { rejected = true; }
        require(rejected, "opt-in source geometry must require explicit admitted preparation before CPU access");
        unchanged();
    };
    denied_cpu_access([&] { entry.ensure_state_materialized(); });
    denied_cpu_access([&] { (void)entry.get_triangles(); });
    denied_cpu_access([&] { (void)entry.get_vertices(); });
    unsigned callback_calls = 0u;
    denied_cpu_access([&] {
        entry.set_facets_with_subdivision({0},
            [&](int, const std::array<Vec3f, 3>&) {
                ++callback_calls;
                return TriangleSelector::FacetSubdivisionMeasurement{};
            }, 4u, 0.0, 0.0, 1);
    });
    denied_cpu_access([&] {
        entry.paint_region({0}, [&](const std::array<Vec3f, 3>&) {
            ++callback_calls;
            return TriangleSelector::RegionCoverage::Full;
        }, EnforcerBlockerType(4), 0.1f, 4u, 1);
    });
    require(callback_calls == 0u &&
        entry.get_orig_size_vertices() == int(mesh.its.vertices.size()) &&
        entry.get_neighbors().size() == mesh.its.indices.size(),
        "rejected geometry operations must not run evaluators; immutable source views remain readable");
    unchanged();
    denied_cpu_access([&] { entry.set_facet(1, EnforcerBlockerType(5)); });
    denied_cpu_access([&] { entry.deserialize(edited, false); });
    denied_cpu_access([&] { entry.deserialize(edited, true); });
    entry.seed_fill_unselect_all_triangles();
    require(entry.get_seed_fill_contour().empty() && entry.no_mutable_source_storage() &&
        entry.source_geometry_deferred() && entry.serialize() == data,
        "empty hover/contour must preserve the zero-storage exact lazy entry");

    auto unfinished = entry.unfinished_isolated_candidate();
    require(unfinished && !entry.can_replace_mutable_state_from(*unfinished) &&
        !entry.replace_mutable_state_from(*unfinished),
        "an unpopulated detached selector must never replace exact lazy authority");
    unchanged();

    // This small CPU adapter tests the no-throw representation swap itself;
    // the hidden-GL suite separately exercises the real budgeted detached
    // production prepare_gpu_fill_exact_snapshot before performing this swap.
    Selector prepared(mesh); prepared.deserialize(data, true);
    require(entry.can_replace_mutable_state_from(prepared) && entry.replace_mutable_state_from(prepared) &&
        !entry.source_geometry_deferred() && !entry.has_deferred_state() && entry.serialize() == data &&
        prepared.source_geometry_deferred() && prepared.no_mutable_source_storage() &&
        prepared.has_deferred_state() && prepared.serialize() == data,
        "admitted representation swap must transfer the lazy-state flag with its exact old payload");
    entry.set_facet(1, EnforcerBlockerType(5));
    require(entry.serialize() == edited, "materialized CPU edit must retain the original split colors");
    const auto before_undo = entry.fill_region_revision();
    require(entry.replace_mutable_state_from(prepared) && entry.source_geometry_deferred() &&
        entry.no_mutable_source_storage() && entry.serialize() == data &&
        !prepared.source_geometry_deferred() && prepared.serialize() == edited &&
        entry.fill_region_revision() != before_undo,
        "Undo-style mutable swap must restore the exact zero-storage lazy representation");
    require(entry.replace_mutable_state_from(prepared) && !entry.source_geometry_deferred() &&
        entry.serialize() == edited && prepared.source_geometry_deferred() &&
        prepared.no_mutable_source_storage() && prepared.serialize() == data,
        "Redo-style mutable swap must restore the edited materialized representation");
    TriangleMesh foreign(mesh.its); Selector wrong(foreign, 0.6f, Mode::DeferredGpuEntry);
    require(wrong.defer_deserialize(data) && !wrong.replace_mutable_state_from(prepared) &&
        wrong.source_geometry_deferred() && wrong.no_mutable_source_storage() && wrong.serialize() == data &&
        prepared.source_geometry_deferred() && prepared.no_mutable_source_storage() && prepared.serialize() == data,
        "cross-mesh swap must preserve both exact lazy owners");
    prepared.reset();
    require(prepared.source_geometry_deferred() && prepared.no_mutable_source_storage() &&
        !prepared.has_deferred_state() && prepared.serialize() == empty,
        "erase-all must clear lazy paint without allocating source geometry or resurrecting its old wire");
    for (unsigned repeat = 0u; repeat < 16u; ++repeat) {
        Selector reentered(mesh, 0.6f, Mode::DeferredGpuEntry);
        require(reentered.defer_deserialize(data) && reentered.serialize() == data &&
            reentered.source_geometry_deferred() && reentered.no_mutable_source_storage(),
            "repeated exact painted reentry must retain zero mutable source-vector capacity");
    }
    std::cout << "PASS opt-in zero-capacity source geometry, eager CPU, invalid atomicity, "
        "explicit preparation barrier, history representation swaps, clear and reentry\n";
}

// Consume real production notifications, rather than checking implementation text.
static void require_only_dirty_source(Selector& selector, int root)
{
    std::vector<int> dirty;
    selector.consume_pending_paint_changed_source_facets(dirty);
    require(dirty == std::vector<int>{root}, "new CPU API lost the original paint source notification");
    selector.consume_pending_render_changed_source_facets(dirty);
    require(dirty == std::vector<int>{root}, "new CPU API lost the original render source notification");
    selector.consume_pending_paint_changed_source_facets(dirty);
    require(dirty.empty(), "paint notifications must drain exactly once");
    selector.consume_pending_render_changed_source_facets(dirty);
    require(dirty.empty(), "render notifications must drain exactly once");
}

static void check_cpu_and_gpu_subdivision_grammar()
{
    // Two long sides and one side below the real brush's edge limit: the root
    // must remain a three-child adaptive split unless full-red is requested.
    indexed_triangle_set its;
    its.vertices = {Vec3f(0,0,0), Vec3f(2,0,0), Vec3f(0,0.005f,0)};
    its.indices = {Vec3i32(0,1,2)};
    TriangleMesh mesh(its);
    Selector adaptive(mesh), red(mesh);
    const Transform3d identity = Transform3d::Identity();
    const auto paint = [&](Selector& selector, bool full_red, float radius, EnforcerBlockerType state) {
        auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(
            Vec3f(0.6f,0.001f,0), Vec3f(0.6f,0.001f,10), radius,
            TriangleSelector::CursorType::CIRCLE, identity, {});
        selector.select_patch(0, std::move(cursor), state, identity, true, 0.f, full_red);
    };
    paint(adaptive, false, 0.2f, EnforcerBlockerType(2));
    paint(red, true, 0.2f, EnforcerBlockerType(2));
    require(adaptive.get_triangles()[0].number_of_split_sides() == 2 &&
        red.get_triangles()[0].number_of_split_sides() == 3,
        "ordinary CPU adaptive subdivision and explicit GPU full-red grammar must remain distinct");
    for (const auto& triangle : red.get_triangles())
        require(!triangle.valid() || !triangle.is_split() || triangle.number_of_split_sides() == 3,
            "GPU-compatible brush introduced a non-red child partition");
    const Vec3f hit_barycentric(0.5f,0.3f,0.2f), outside(0.05f,0.9f,0.05f);
    for (Selector* selector : {&adaptive, &red}) {
        EnforcerBlockerType state;
        require(selector->query_source_facet_state_at_barycentric(0, hit_barycentric, state) &&
            state == EnforcerBlockerType(2), "real Circle brush missed the interior hit");
        require(selector->query_source_facet_state_at_barycentric(0, outside, state) &&
            state == EnforcerBlockerType::NONE, "Circle subdivision colored an outside point");
        require_only_dirty_source(*selector, 0);
    }
    paint(red, true, 0.05f, EnforcerBlockerType::NONE);
    EnforcerBlockerType erased;
    require(red.query_source_facet_state_at_barycentric(0, hit_barycentric, erased) &&
        erased == EnforcerBlockerType::NONE, "GPU-compatible CPU eraser failed to remove the hit color");
    require_only_dirty_source(red, 0);
    std::cout << "PASS merge CPU adaptive and GPU full-red real Circle paint/erase\n";
}

static void check_region_world_transform_and_protection()
{
    using Coverage = TriangleSelector::RegionCoverage;
    indexed_triangle_set its;
    its.vertices = {Vec3f(0,0,0), Vec3f(2,0,0), Vec3f(0,0.5f,0)};
    its.indices = {Vec3i32(0,1,2)};
    TriangleMesh mesh(its);
    Transform3f world = Transform3f::Identity();
    world.linear() = Vec3f(4.f,2.f,1.f).asDiagonal();
    indexed_triangle_set transformed = its;
    for (auto& vertex : transformed.vertices) vertex = world * vertex;
    TriangleMesh world_mesh(transformed);
    Selector local(mesh), explicit_world(mesh), reference(world_mesh);
    const auto coverage = [](float threshold) {
        return [threshold](const std::array<Vec3f, 3>& triangle) {
            const float lo = std::min({triangle[0].x(), triangle[1].x(), triangle[2].x()});
            const float hi = std::max({triangle[0].x(), triangle[1].x(), triangle[2].x()});
            return hi <= threshold ? Coverage::None : lo >= threshold ? Coverage::Full : Coverage::Partial;
        };
    };
    // No cursor was ever created. Reprojection must use its explicit transform.
    const auto unscaled = local.paint_region({0}, coverage(1.f), EnforcerBlockerType(2), 3.f, 64u, 1);
    const auto scaled = explicit_world.paint_region({0}, coverage(1.f), EnforcerBlockerType(2),
        3.f, 64u, 1, nullptr, nullptr, &world);
    const auto expected = reference.paint_region({0}, coverage(4.f), EnforcerBlockerType(2), 3.f, 64u, 1);
    require(unscaled.nodes_created == 0u && scaled.nodes_created > 0u &&
        scaled.nodes_created == expected.nodes_created && explicit_world.serialize() == reference.serialize(),
        "explicit nonuniform edge measurement must match independently transformed geometry");
    require(explicit_world.get_triangles()[0].is_split(), "world-space region boundary was collapsed away");
    require_only_dirty_source(explicit_world, 0);

    Selector bounded(mesh);
    const auto partial = [](const std::array<Vec3f, 3>&) { return Coverage::Partial; };
    const auto exhausted = bounded.paint_region({0}, partial, EnforcerBlockerType(4), 0.01f, 0u, 10);
    require(exhausted.node_budget_exhausted && exhausted.nodes_created == 0u &&
        exhausted.facets_touched == 1u && !bounded.get_triangles()[0].is_split() &&
        bounded.get_triangles()[0].get_state() == EnforcerBlockerType(4),
        "region node budget must retain mainline conservative contact coloring without allocating children");
    require_only_dirty_source(bounded, 0);

    Selector canceled(mesh);
    canceled.set_edge_limit(0.3f);
    const float old_limit = canceled.edge_limit_squared();
    unsigned cancel_calls = 0u;
    const auto stopped = canceled.paint_region({0}, partial, EnforcerBlockerType(2), 0.001f,
        65536u, 10, [&] { ++cancel_calls; return true; });
    require(stopped.canceled && cancel_calls == 1u && stopped.nodes_created > 0u &&
        stopped.nodes_created <= 65536u && canceled.edge_limit_squared() == old_limit,
        "region cancellation must stop recursive work and restore the prior brush edge limit");
    require_only_dirty_source(canceled, 0);
    std::cout << "PASS merge region explicit nonuniform transform, node budget, cancellation and edge restore\n";
}

static void check_reprojection_dirty_and_subdivision_limits(const TriangleMesh& mesh)
{
    using Coverage = TriangleSelector::RegionCoverage;
    Selector recolor(mesh);
    TriangleSelector::FillRegionGraph graph;
    // State refresh reuses a geometry-only graph. The default state-filtered
    // traversal graph deliberately has no reusable topology qualification.
    require(recolor.build_fill_region_graph(-1.f, false, 16u << 20u, graph, true) &&
        graph.validated_symmetric && graph.topology_owner &&
        graph.facets == std::vector<int>{0,1} && graph.states == std::vector<uint32_t>{0u,0u},
        "region recolor fixture must admit a validated reusable topology graph with exact initial states");
    const auto graph_owner = graph.topology_owner;
    const auto graph_facets = graph.facets;
    const auto graph_offsets = graph.offsets, graph_neighbors = graph.neighbors;
    const auto revision = recolor.fill_region_revision(), topology = recolor.fill_region_topology_revision();
    const std::vector<char> only_second{0,1};
    const auto region = recolor.paint_region({1}, [](const std::array<Vec3f,3>&) { return Coverage::Full; },
        EnforcerBlockerType(4), 0.1f, 0u, 0, nullptr, &only_second);
    require(region.facets_touched == 1u && region.nodes_created == 0u &&
        recolor.fill_region_revision() != revision && recolor.fill_region_topology_revision() == topology &&
        graph.revision != recolor.fill_region_revision(), "pure region recolor must invalidate state without changing topology");
    require(recolor.get_triangles()[0].get_state() == EnforcerBlockerType::NONE &&
        recolor.get_triangles()[1].get_state() == EnforcerBlockerType(4),
        "region paintable mask must protect the neighboring original root");
    require_only_dirty_source(recolor, 1);
    require(recolor.refresh_fill_region_graph_states(graph) && graph.revision == recolor.fill_region_revision(),
        "same-topology fill graph must refresh after region recolor");
    require(graph.topology_owner == graph_owner && graph.topology_revision == topology &&
        graph.facets == graph_facets && graph.offsets == graph_offsets && graph.neighbors == graph_neighbors,
        "state refresh must retain the admitted topology identity and exact geometry CSR");
    for (size_t i = 0; i < graph.facets.size(); ++i)
        require(graph.states[i] == uint32_t(graph.facets[i] == 1 ? 4 : 0),
            "refreshed fill state graph retained pre-reprojection colors");

    const auto evaluator = [](int, const std::array<Vec3f, 3>& triangle) {
        TriangleSelector::FacetSubdivisionMeasurement result;
        result.surface_area = 0.5 * double((triangle[1]-triangle[0]).cross(triangle[2]-triangle[0]).norm());
        result.error_area = result.surface_area * 0.5;
        result.dominant_state = ((triangle[0].x()+triangle[1].x()+triangle[2].x()) / 3.f > 1.5f) ?
            EnforcerBlockerType(2) : EnforcerBlockerType::NONE;
        return result;
    };
    Selector subdivided(mesh);
    const auto refined = subdivided.set_facets_with_subdivision({1}, evaluator, 4u, 0.0, 0.0, 10);
    require(refined.node_budget_exhausted && refined.nodes_created == 4u && refined.error_area > 0.0 &&
        subdivided.get_triangles()[1].number_of_split_sides() == 3,
        "area-error subdivision must respect the actual four-node budget and preserve mixed children");
    require_only_dirty_source(subdivided, 1);
    Selector shallow(mesh);
    const auto depth = shallow.set_facets_with_subdivision({1}, evaluator, 4u, 0.0, 0.0, 0);
    require(depth.depth_limit_reached && !depth.node_budget_exhausted && depth.nodes_created == 0u,
        "area-error subdivision must retain its depth protection");
    require_only_dirty_source(shallow, 1);
    Selector canceled(mesh);
    unsigned cancel_calls = 0u;
    const auto stopped = canceled.set_facets_with_subdivision({1}, evaluator, 8192u, 0.0, 0.0, 10,
        [&] { ++cancel_calls; return true; });
    require(stopped.canceled && cancel_calls == 1u && stopped.nodes_created > 0u && stopped.nodes_created <= 8192u,
        "area-error subdivision cancellation must bound priority-queue work");
    require_only_dirty_source(canceled, 1);
    std::cout << "PASS merge new CPU APIs source dirty, fill refresh, node/depth limits and cancellation\n";
}

static void check_getter_materialization_and_real_budget_denial(const TriangleMesh& mesh,
    const TriangleSelector::TriangleSplittingData& data,
    const TriangleSelector::TriangleSplittingData& edited)
{
    Selector exact(mesh); exact.deserialize(data, true);
    Selector delayed(mesh);
    for (bool triangles : {true, false}) {
        require(delayed.defer_deserialize(data), "getter deferred annotation fixture");
        const auto revision = delayed.fill_region_revision(), topology = delayed.fill_region_topology_revision();
        if (triangles)
            require(delayed.get_triangles().size() == exact.get_triangles().size(), "triangle getter exposed unexpanded roots");
        else
            require(delayed.get_vertices().size() == exact.get_vertices().size(), "vertex getter exposed unexpanded vertices");
        require(!delayed.has_deferred_state() && delayed.serialize() == data &&
            delayed.fill_region_revision() == revision && delayed.fill_region_topology_revision() == topology,
            "CPU getter materialization must preserve exact annotation and semantic generations");
    }
    Selector expected_cpu_edit(mesh); expected_cpu_edit.deserialize(data, true);
    expected_cpu_edit.set_facet(1, EnforcerBlockerType(4));
    const std::vector<char> only_second{0,1};
    for (bool region : {true, false}) {
        Selector deferred_edit(mesh);
        require(deferred_edit.defer_deserialize(data), "new CPU operation deferred fixture");
        if (region)
            deferred_edit.paint_region({1}, [](const std::array<Vec3f,3>&) {
                return TriangleSelector::RegionCoverage::Full;
            }, EnforcerBlockerType(4), 0.1f, 0u, 0, nullptr, &only_second);
        else
            deferred_edit.set_facets_with_subdivision({1}, [](int, const std::array<Vec3f,3>&) {
                return TriangleSelector::FacetSubdivisionMeasurement{EnforcerBlockerType(4), 2.0, 0.0};
            }, 0u, 0.0, 0.0, 0);
        require(!deferred_edit.has_deferred_state() &&
            deferred_edit.serialize() == expected_cpu_edit.serialize(),
            "new CPU operation must materialize exact deferred paint and preserve an untouched mixed root");
        require_only_dirty_source(deferred_edit, 1);
    }
    TriangleSelector::StateOnlySyncPlan plan;
    TriangleSelector::StateOnlySyncFailure failure;
    require(exact.prepare_state_only_deserialize(edited, plan, 16u << 20u, &failure) && plan.ready(),
        "actual bounded recolor preparation fixture");
    const auto revision = exact.fill_region_revision(), topology = exact.fill_region_topology_revision();
    const auto retained_plan_bytes = plan.owned_bytes(), changed = plan.changed_leaf_count();
    require(!exact.prepare_state_only_deserialize(edited, plan, 0u, &failure) &&
        failure == TriangleSelector::StateOnlySyncFailure::HostBudget && plan.ready() &&
        plan.owned_bytes() == retained_plan_bytes && plan.changed_leaf_count() == changed &&
        exact.serialize() == data && exact.fill_region_revision() == revision &&
        exact.fill_region_topology_revision() == topology && exact.state_only_sync_plan_current(plan),
        "real zero-byte host admission denial must preserve the prior exact annotation and prepared plan");
    require(exact.apply_state_only_deserialize(plan) && exact.serialize() == edited,
        "budget denial consumed or corrupted the previously admitted exact plan");
    std::cout << "PASS merge deferred CPU geometry getters and actual host-budget failure atomicity\n";
}

int main() try {
    indexed_triangle_set its;
    its.vertices = {Vec3f(0,0,0), Vec3f(2,0,0), Vec3f(0,2,0), Vec3f(2,2,0)};
    its.indices = {Vec3i32(0,1,2), Vec3i32(2,1,3)};
    TriangleMesh mesh(its);
    Selector eager(mesh);
    TriangleSelector::SourceFacetMicroCellImport split;
    split.facet_idx = 0; split.subdivision_level = 2;
    split.cell_states = {{Vec3f(4,1,1)/6.f, EnforcerBlockerType(22)},
        {Vec3f(1,4,1)/6.f, EnforcerBlockerType(2)},
        {Vec3f(1,1,4)/6.f, EnforcerBlockerType(0)},
        {Vec3f(1,1,1)/3.f, EnforcerBlockerType(1)}};
    require(eager.import_source_facet_micro_cells_atomic({split}).success, "mixed split fixture");
    eager.set_facet(1, EnforcerBlockerType(19));
    const auto data = eager.serialize();
    Selector lazy(mesh);
    require(lazy.defer_deserialize(data), "canonical split/extended-state admission");
    require(lazy.has_deferred_state() && lazy.allocated_triangles() == its.indices.size(),
        "deferral expanded subdivision geometry");
    require(lazy.serialize() == data && lazy.has_deferred_state(), "serialization must not expand");
    lazy.seed_fill_unselect_all_triangles();
    require(lazy.get_seed_fill_contour().empty() && lazy.has_deferred_state(), "empty hover expanded paint");
    const auto revision = lazy.fill_region_revision();
    std::vector<TriangleSelector::SourceFacetStateSummary> a, b;
    eager.build_source_facet_state_summary(a); lazy.build_source_facet_state_summary(b);
    require(!lazy.has_deferred_state() && lazy.fill_region_revision() == revision && a.size() == b.size(),
        "materialization changed semantic revision");
    for (size_t i = 0; i < a.size(); ++i)
        require(a[i].state == b[i].state && a[i].mixed == b[i].mixed, "state summary differs");
    require(lazy.serialize() == data, "materialization changed exact tree/color encoding");

    require(lazy.defer_deserialize(data), "rearm lazy selector");
    eager.set_facet(1, EnforcerBlockerType(5)); lazy.set_facet(1, EnforcerBlockerType(5));
    require(!lazy.has_deferred_state() && lazy.serialize() == eager.serialize(),
        "CPU edit lost another facet's deferred splits");
    const auto edited = eager.serialize();
    auto corrupted = data; corrupted.bitstream.pop_back();
    require(!lazy.defer_deserialize(corrupted) && lazy.serialize() == edited, "truncation changed current value");
    require(!lazy.defer_deserialize(data, EnforcerBlockerType(2)) && lazy.serialize() == edited,
        "deferred path bypassed filament clamping");
    corrupted = data; corrupted.used_states[22] = false;
    require(!lazy.defer_deserialize(corrupted), "inconsistent state metadata admitted");
    corrupted = data; corrupted.triangles_to_split.back().bitstream_start_idx = 0;
    require(!lazy.defer_deserialize(corrupted), "overlapping tree mappings admitted");

    Selector previous(mesh);
    require(previous.defer_deserialize(data), "history baseline deferral");
    const auto old_revision = lazy.fill_region_revision();
    require(lazy.replace_mutable_state_from(previous) && lazy.has_deferred_state() &&
        lazy.serialize() == data && previous.serialize() == edited &&
        lazy.fill_region_revision() != old_revision, "undo swap lost value or revision");
    require(lazy.replace_mutable_state_from(previous) && lazy.serialize() == edited &&
        previous.has_deferred_state() && previous.serialize() == data, "redo swap lost deferred payload");
    TriangleMesh other_mesh(its); Selector other(other_mesh);
    require(!other.replace_mutable_state_from(previous) && previous.serialize() == data,
        "cross-mesh swap consumed the history payload");
    previous.reset();
    require(!previous.has_deferred_state() && previous.serialize().triangles_to_split.empty(),
        "erase-all resurrected deferred paint");

    Selector source(mesh); source.set_facet(1, EnforcerBlockerType(7));
    require(lazy.defer_deserialize(data), "nonreset import baseline");
    eager.deserialize(data, true);
    eager.deserialize(source.serialize(), false); lazy.deserialize(source.serialize(), false);
    require(lazy.serialize() == eager.serialize(), "nonreset import dropped deferred roots");
    require(lazy.defer_deserialize(data), "region graph baseline");
    TriangleSelector::FillRegionGraph graph;
    const auto graph_revision = lazy.fill_region_revision();
    require(lazy.build_fill_region_graph(-1.f, false, 16u << 20u, graph) &&
        graph.revision == graph_revision && !lazy.has_deferred_state(), "region graph used unexpanded roots");
    check_optin_source_geometry_contract(mesh, data, edited);
    check_shared_conversion_geometry(mesh, data, edited);
    check_cpu_and_gpu_subdivision_grammar();
    check_region_world_transform_and_protection();
    check_reprojection_dirty_and_subdivision_limits(mesh);
    check_getter_materialization_and_real_budget_denial(mesh, data, edited);
    std::cout << "PASS deferred selector exact value, CPU edits, region, invalid data, erase and history swaps\n";
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n'; return 1;
}
