#include "slic3r/GUI/GpuSurfacePaint/Operations/RegionEdit.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/StrokeQueue.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <set>
#include <stdexcept>
using namespace Slic3r;
using namespace Slic3r::GUI;
static void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
struct Probe : TriangleSelector {
    using TriangleSelector::TriangleSelector;
    using TriangleSelector::make_isolated_state_only_selector;
    using TriangleSelector::copy_isolated_state_only_snapshot_step;
    using TriangleSelector::isolated_state_only_snapshot_current;
    using TriangleSelector::isolated_state_only_storage_bytes;
    Vec3f center(int leaf) const {
        const auto& t = m_triangles[leaf];
        return (m_vertices[t.verts_idxs[0]].v + m_vertices[t.verts_idxs[1]].v + m_vertices[t.verts_idxs[2]].v) / 3.f;
    }
    int source(int leaf) const { return m_triangles[leaf].source_triangle; }
    std::set<int> selected() const {
        std::set<int> out;
        for (int i = 0; i < int(m_triangles.size()); ++i)
            if (m_triangles[i].valid() && !m_triangles[i].is_split() && m_triangles[i].is_selected_by_seed_fill()) out.insert(i);
        return out;
    }
    struct GeometrySnapshot {
        std::vector<int> nodes;
        std::vector<uint32_t> vertex_bits;
        const void* triangle_data = nullptr;
        const void* vertex_data = nullptr;
        size_t triangle_capacity = 0u, vertex_capacity = 0u, node_count = 0u;
        bool operator==(const GeometrySnapshot& other) const {
            return nodes == other.nodes && vertex_bits == other.vertex_bits &&
                triangle_data == other.triangle_data && vertex_data == other.vertex_data &&
                triangle_capacity == other.triangle_capacity && vertex_capacity == other.vertex_capacity &&
                node_count == other.node_count;
        }
    };
    GeometrySnapshot geometry_snapshot() const {
        GeometrySnapshot out;
        out.triangle_data = m_triangles.data(); out.vertex_data = m_vertices.data();
        out.triangle_capacity = m_triangles.capacity(); out.vertex_capacity = m_vertices.capacity();
        out.node_count = m_triangles.size();
        out.nodes = {m_orig_size_indices, m_orig_size_vertices, m_invalid_triangles};
        for (const auto& triangle : m_triangles) {
            out.nodes.push_back(int(triangle.valid()));
            out.nodes.push_back(triangle.source_triangle);
            out.nodes.push_back(triangle.number_of_split_sides());
            out.nodes.push_back(triangle.is_split() ? triangle.special_side() : -1);
            out.nodes.insert(out.nodes.end(), triangle.verts_idxs.begin(), triangle.verts_idxs.end());
            if (triangle.is_split())
                for (int child = 0; child <= triangle.number_of_split_sides(); ++child)
                    out.nodes.push_back(triangle.children[child]);
        }
        for (const auto& vertex : m_vertices) {
            out.nodes.push_back(vertex.ref_cnt);
            for (int axis = 0; axis < 3; ++axis) {
                uint32_t bits;
                std::memcpy(&bits, &vertex.v(axis), sizeof(bits));
                out.vertex_bits.push_back(bits);
            }
        }
        return out;
    }
    void recolor_leaves_without_merging(int root, EnforcerBlockerType state) {
        ensure_state_materialized();
        for (auto& triangle : m_triangles)
            if (triangle.valid() && !triangle.is_split() && triangle.source_triangle == root &&
                triangle.get_state() != state) {
                triangle.set_state(state);
                mark_paint_source_facet_changed(root);
            }
    }
    void corrupt_split_geometry(unsigned fault) {
        require(m_triangles[0].is_split(), "geometry validation split fixture");
        auto& child = m_triangles[m_triangles[0].children[0]];
        if (fault == 0u) child.source_triangle = 1;
        else if (fault == 1u) std::swap(child.verts_idxs[0], child.verts_idxs[1]);
        else {
            require(m_vertices.size() > size_t(m_orig_size_vertices), "midpoint validation fixture");
            m_vertices[m_orig_size_vertices].v.x() += 0.125f;
        }
    }
};
static std::set<int> reachable(const TriangleSelector::FillRegionGraph& graph, uint32_t seed) {
    std::vector<uint32_t> stack{seed}; std::set<uint32_t> visited;
    std::set<int> out;
    while (!stack.empty()) {
        const auto i = stack.back(); stack.pop_back();
        if (!visited.insert(i).second) continue;
        out.insert(graph.facets[i]);
        for (auto e = graph.offsets[i]; e < graph.offsets[i + 1]; ++e) stack.push_back(graph.neighbors[e]);
    }
    return out;
}
static void check_graph(Probe& selector) {
    constexpr uint64_t budget = 16u << 20;
    for (float angle : {-1.f, 0.f, 30.f, 90.f}) {
        TriangleSelector::FillRegionGraph graph;
        require(selector.build_fill_region_graph(angle, false, budget, graph), "exact graph admission");
        const auto before = selector.serialize();
        for (uint32_t i = 0; i < graph.facets.size(); ++i) {
            const int leaf = graph.facets[i];
            selector.bucket_fill_select_triangles(selector.center(leaf), selector.source(leaf), {}, angle, true, true);
            require(selector.selected() == reachable(graph, i), "GPU graph differs from original CPU fill reachability");
        }
        require(selector.serialize() == before && graph.revision == selector.fill_region_revision(), "read-only selection mutated paint/revision");
        std::vector<SurfacePaintCellKey> keys;
        require(selector.fill_region_cell_keys(graph, budget, keys) && keys.size() == graph.facets.size(), "canonical leaf addressing");
        require(std::set<SurfacePaintCellKey>(keys.begin(), keys.end()).size() == keys.size(), "aliased logical leaves");
        auto sentinel = graph;
        require(!selector.build_fill_region_graph(angle, false, 1u, sentinel) && sentinel.facets == graph.facets, "budget rejection changed graph");
        const auto revision = selector.fill_region_revision();
        selector.deserialize(before, true);
        require(selector.serialize() == before, "fill selection/re-entry changed serialized split topology or colors");
        require(selector.fill_region_revision() != revision && !selector.fill_region_cell_keys(graph, budget, keys), "deserialize reused stale labels");
    }
}
static TriangleSelector::FillRegionGraph topology_graph(Probe& selector, bool gap_analysis = true) {
    TriangleSelector::FillRegionGraph graph;
    require(selector.build_fill_region_graph(-1.f, gap_analysis, 16u << 20, graph, true), "topology graph admission");
    require(graph.validated_symmetric && graph.topology_owner &&
        graph.revision == selector.fill_region_revision() &&
        graph.topology_revision == selector.fill_region_topology_revision(), "topology graph qualification");
    return graph;
}
static void require_refresh_rejected(Probe& selector, TriangleSelector::FillRegionGraph& graph) {
    const auto facets = graph.facets;
    const auto offsets = graph.offsets;
    const auto neighbors = graph.neighbors;
    require(!selector.refresh_fill_region_graph_states(graph), "stale/invalid topology graph refreshed");
    require(graph.revision == 0 && graph.topology_revision == 0 && !graph.topology_owner &&
        !graph.validated_symmetric && graph.states.empty() && graph.neighbor_states.empty(),
        "failed refresh retained qualified or partially updated state");
    require(graph.facets == facets && graph.offsets == offsets && graph.neighbors == neighbors,
        "failed refresh partially changed geometry");
}
static void check_topology_cache(const TriangleMesh& mesh, const TriangleSelector::SourceFacetMicroCellImport& split) {
    Probe selector(mesh);
    auto graph = topology_graph(selector);
    const auto initial = graph;
    TriangleSelector::FillRegionGraph bounded;
    require(selector.build_fill_region_graph(-1.f, false, 256u, bounded, true),
        "initial four-face topology was rejected by phantom neighbor-table/state-buffer budget");
    require(bounded.topology_owner && bounded.facets == initial.facets &&
        bounded.offsets == initial.offsets && bounded.neighbors == initial.neighbors && bounded.states == initial.states,
        "bounded initial graph changed exact geometry or colors");
    const uint64_t retained_bytes = uint64_t(bounded.facets.capacity()) * sizeof(int) +
        uint64_t(bounded.offsets.capacity() + bounded.neighbors.capacity() + bounded.states.capacity() +
                 bounded.neighbor_states.capacity()) * sizeof(uint32_t) +
        uint64_t(bounded.areas.capacity()) * sizeof(double);
    require(retained_bytes <= 256u, "bounded graph retained vector capacities beyond admission budget");
    const auto state_buffer = graph.states.data();
    const auto neighbor_state_buffer = graph.neighbor_states.data();
    Probe independent_selector(mesh);
    const auto independent_graph = topology_graph(independent_selector);
    require(independent_graph.revision == initial.revision &&
        independent_graph.topology_revision == initial.topology_revision &&
        independent_graph.topology_owner != initial.topology_owner,
        "independent selectors with equal revisions shared an upload identity");
    auto fill_graph = topology_graph(selector, false);
    const auto fill_owner = fill_graph.topology_owner;
    selector.set_facet(0, EnforcerBlockerType(2));
    require(selector.refresh_fill_region_graph_states(fill_graph) && fill_graph.states[0] == 2 &&
        fill_graph.neighbor_states.empty() && fill_graph.topology_owner == fill_owner,
        "same-color fill state refresh failed without gap metadata");
    require(selector.fill_region_revision() != initial.revision &&
        selector.fill_region_topology_revision() == initial.topology_revision, "color edit invalidated geometry topology");
    require(selector.refresh_fill_region_graph_states(graph) && graph.states[0] == 2 &&
        graph.states[1] == 0 && graph.neighbor_states[1] == 2, "color refresh missed same-state/gap barriers");
    selector.remap_states({1, 3});
    require(selector.fill_region_topology_revision() == initial.topology_revision &&
        selector.refresh_fill_region_graph_states(graph) && graph.states[0] == 3 &&
        graph.neighbor_states[1] == 3, "filament remap failed to reuse topology with refreshed barriers");
    require(graph.topology_owner == initial.topology_owner && graph.facets == initial.facets &&
        graph.offsets == initial.offsets && graph.neighbors == initial.neighbors && graph.areas == initial.areas,
        "state-only refresh changed topology/upload identity");
    require(graph.states.data() == state_buffer && graph.neighbor_states.data() == neighbor_state_buffer,
        "state refresh replaced existing buffers instead of updating in place");
    auto rebuilt = topology_graph(selector);
    require(rebuilt.topology_owner != graph.topology_owner && rebuilt.topology_revision == graph.topology_revision &&
        rebuilt.offsets == graph.offsets && rebuilt.neighbors == graph.neighbors,
        "rebuilding identical topology reused an old upload identity");
    auto budget_rejected = graph;
    require(!selector.build_fill_region_graph(-1.f, true, 1u, budget_rejected, true) &&
        budget_rejected.topology_owner == graph.topology_owner && budget_rejected.states == graph.states,
        "rejected graph build replaced the previous upload identity/state");

    // An invalid tail must be rejected before any state buffer is updated.
    auto invalid = graph;
    invalid.facets.back() = int(mesh.its.indices.size());
    selector.set_facet(1, EnforcerBlockerType(1));
    require_refresh_rejected(selector, invalid);
    require(selector.refresh_fill_region_graph_states(graph) && graph.states[1] == 1 &&
        graph.topology_owner == initial.topology_owner, "failed graph copy refresh poisoned its valid sibling");
    invalid = graph;
    invalid.neighbors.back() = UINT32_MAX;
    require_refresh_rejected(selector, invalid);
    invalid = graph;
    invalid.neighbor_states.pop_back();
    require_refresh_rejected(selector, invalid);

    const auto before_split = graph.topology_revision;
    require(selector.import_source_facet_micro_cells_atomic({split}).success, "topology cache split fixture");
    require(selector.fill_region_topology_revision() != before_split, "split import retained topology revision");
    require_refresh_rejected(selector, graph);
    graph = topology_graph(selector);
    require(graph.topology_owner != initial.topology_owner && graph.facets.size() > initial.facets.size(),
        "split graph retained old upload identity/leaves");
    selector.set_facet(0, EnforcerBlockerType::NONE);
    require_refresh_rejected(selector, graph);
    graph = topology_graph(selector);
    require(graph.facets.size() == mesh.its.indices.size(), "root assignment failed to collapse split topology");
    selector.garbage_collect();
    require_refresh_rejected(selector, graph);
    graph = topology_graph(selector);
    selector.reset();
    require_refresh_rejected(selector, graph);

    selector.set_facet(0, EnforcerBlockerType(2));
    const auto painted = selector.serialize();
    graph = topology_graph(selector);
    selector.deserialize(painted, true);
    require(selector.serialize() == painted, "reset deserialize changed paint fixture");
    require_refresh_rejected(selector, graph);
    graph = topology_graph(selector);
    selector.deserialize(painted, false);
    require(selector.serialize() == painted, "overlay deserialize changed paint fixture");
    require_refresh_rejected(selector, graph);

    // History swaps invalidate both selectors; swapping back models redo.
    Probe prepared(mesh);
    prepared.set_facet(1, EnforcerBlockerType(3));
    const auto alternate = prepared.serialize();
    graph = topology_graph(selector);
    auto prepared_graph = topology_graph(prepared);
    require(selector.replace_mutable_state_from(prepared) && selector.serialize() == alternate &&
        prepared.serialize() == painted, "history selector swap changed payload");
    require_refresh_rejected(selector, graph);
    require_refresh_rejected(prepared, prepared_graph);
    graph = topology_graph(selector);
    prepared_graph = topology_graph(prepared);
    require(selector.replace_mutable_state_from(prepared) && selector.serialize() == painted &&
        prepared.serialize() == alternate, "history selector redo changed payload");
    require_refresh_rejected(selector, graph);
    require_refresh_rejected(prepared, prepared_graph);

    require(selector.import_source_facet_micro_cells_atomic({split}).success, "deferred topology split fixture");
    const auto split_payload = selector.serialize();
    graph = topology_graph(selector);
    require(selector.defer_deserialize(split_payload) && selector.has_deferred_state(), "deferred topology admission");
    const auto deferred_revision = selector.fill_region_revision();
    const auto deferred_topology_revision = selector.fill_region_topology_revision();
    require(deferred_revision != graph.revision && deferred_topology_revision != graph.topology_revision,
        "deferred history import retained old graph revisions");
    selector.ensure_state_materialized();
    require(!selector.has_deferred_state() && selector.serialize() == split_payload &&
        selector.fill_region_revision() == deferred_revision &&
        selector.fill_region_topology_revision() == deferred_topology_revision,
        "representation-only materialization changed logical topology/content revisions");
    require_refresh_rejected(selector, graph);
    require(selector.defer_deserialize(split_payload), "deferred graph-build fixture");
    const auto build_revision = selector.fill_region_revision();
    const auto build_topology_revision = selector.fill_region_topology_revision();
    graph = topology_graph(selector);
    require(!selector.has_deferred_state() && selector.fill_region_revision() == build_revision &&
        selector.fill_region_topology_revision() == build_topology_revision,
        "graph-triggered materialization changed logical revisions");
    const auto materialized_owner = graph.topology_owner;
    require(selector.refresh_fill_region_graph_states(graph) && graph.topology_owner == materialized_owner,
        "materialized graph could not reuse its upload identity");
}
static void check_state_only_sync(const TriangleMesh& mesh, const TriangleSelector::SourceFacetMicroCellImport& split) {
    using Plan = TriangleSelector::StateOnlySyncPlan;
    Probe selector(mesh), recolored(mesh);
    require(selector.import_source_facet_micro_cells_atomic({split}).success, "state-only split fixture");
    recolored.deserialize(selector.serialize(), true);
    recolored.recolor_leaves_without_merging(0, EnforcerBlockerType(3));
    const auto incoming = recolored.serialize();
    std::vector<int> dirty;
    selector.consume_pending_paint_changed_source_facets(dirty);
    selector.consume_pending_render_changed_source_facets(dirty);
    selector.set_facet(1, EnforcerBlockerType(1)); // Preserve unrelated pending dirty work during sync.
    auto graph = topology_graph(selector, false);
    const auto topology_before = graph;
    const auto geometry = selector.geometry_snapshot();
    selector.bucket_fill_select_triangles(selector.center(3), 3, {}, -1.f, true, true);
    require(!selector.selected().empty(), "state-only selection invalidation fixture");
    const auto old_selection = selector.selected();
    const auto before = selector.serialize();
    const auto revision = selector.fill_region_revision();
    const auto topology_revision = selector.fill_region_topology_revision();
    const auto selection_revision = selector.seed_fill_selection_revision();
    Plan plan;
    require(selector.prepare_state_only_deserialize(incoming, plan) && plan.ready() &&
        plan.changed_leaf_count() == 5u && plan.verified_leaf_count() == graph.facets.size() &&
        plan.verified_node_count() == geometry.node_count, "state-only plan did not verify the complete live tree");
    require(selector.serialize() == before && selector.geometry_snapshot() == geometry &&
        selector.selected() == old_selection && selector.fill_region_revision() == revision &&
        selector.fill_region_topology_revision() == topology_revision &&
        selector.seed_fill_selection_revision() == selection_revision,
        "state-only preparation modified live paint, geometry, selection or revisions");
    require(selector.apply_state_only_deserialize(plan) && !plan.ready() && selector.serialize() == incoming,
        "state-only publication failed or did not consume its plan");
    require(selector.geometry_snapshot() == geometry && selector.fill_region_topology_revision() == topology_revision &&
        selector.fill_region_revision() != revision && selector.seed_fill_selection_revision() != selection_revision &&
        selector.selected().empty(), "state-only publication changed geometry or retained stale hover selection");
    require(selector.refresh_fill_region_graph_states(graph) && graph.topology_owner == topology_before.topology_owner &&
        graph.facets == topology_before.facets && graph.offsets == topology_before.offsets &&
        graph.neighbors == topology_before.neighbors, "state-only publication invalidated exact CSR topology");
    for (size_t node = 0u; node < graph.facets.size(); ++node)
        if (selector.source(graph.facets[node]) == 0)
            require(graph.states[node] == 3u, "state-only publication missed a split leaf color");
    require(!selector.apply_state_only_deserialize(plan), "consumed state-only plan applied twice");
    selector.consume_pending_paint_changed_source_facets(dirty);
    require(dirty.size() == 2u && std::set<int>(dirty.begin(), dirty.end()) == std::set<int>({0, 1}), "state-only sync lost or duplicated pending paint roots");
    selector.consume_pending_render_changed_source_facets(dirty);
    require(dirty.size() == 2u && std::set<int>(dirty.begin(), dirty.end()) == std::set<int>({0, 1}), "state-only sync lost or duplicated pending render roots");

    // Rejected incoming data must preserve a previously prepared valid plan,
    // even when rejection occurs after traversing part of the split tree.
    selector.bucket_fill_select_triangles(selector.center(3), 3, {}, -1.f, true, true);
    Plan unchanged;
    require(selector.prepare_state_only_deserialize(incoming, unchanged) && unchanged.ready() &&
        unchanged.changed_leaf_count() == 0u, "state-only no-change plan fixture");
    const auto reject_input = [&](const TriangleSelector::TriangleSplittingData& invalid) {
        const auto value = selector.serialize();
        const auto nodes = selector.geometry_snapshot();
        const auto selected = selector.selected();
        const auto content = selector.fill_region_revision();
        const auto topology = selector.fill_region_topology_revision();
        const auto selection = selector.seed_fill_selection_revision();
        const auto verified_leaves = unchanged.verified_leaf_count();
        const auto verified_nodes = unchanged.verified_node_count();
        Plan fresh;
        require(!selector.prepare_state_only_deserialize(invalid, fresh) && !fresh.ready(),
            "invalid incoming state-only payload was admitted");
        require(!selector.prepare_state_only_deserialize(invalid, unchanged) && unchanged.ready() &&
            unchanged.changed_leaf_count() == 0u && unchanged.verified_leaf_count() == verified_leaves &&
            unchanged.verified_node_count() == verified_nodes, "rejected prepare overwrote an earlier valid plan");
        require(selector.serialize() == value && selector.geometry_snapshot() == nodes && selector.selected() == selected &&
            selector.fill_region_revision() == content && selector.fill_region_topology_revision() == topology &&
            selector.seed_fill_selection_revision() == selection, "rejected prepare partially changed the live selector");
    };
    auto invalid = incoming;
    invalid.triangles_to_split.front().triangle_idx = -1;
    reject_input(invalid);
    invalid = incoming;
    invalid.triangles_to_split.front().bitstream_start_idx = 1;
    reject_input(invalid);
    invalid = incoming;
    invalid.triangles_to_split.push_back(invalid.triangles_to_split.front());
    reject_input(invalid);
    invalid = incoming;
    invalid.bitstream.resize(invalid.bitstream.size() - 4u);
    reject_input(invalid);
    invalid = incoming;
    invalid.used_states[3] = false;
    reject_input(invalid);
    invalid = incoming;
    invalid.bitstream.clear();
    const auto append_nibble = [&](unsigned value) {
        for (unsigned bit = 0u; bit < 4u; ++bit)
            invalid.bitstream.push_back((value & (1u << bit)) != 0u);
    };
    append_nibble(3u); // Existing four-child root descriptor.
    append_nibble(12u);
    for (unsigned extension = 0u; extension < 16u; ++extension) append_nibble(15u);
    append_nibble(13u); // 3 + 16 * 15 + 13 = 256, outside the state domain.
    for (unsigned child = 0u; child < 3u; ++child) { append_nibble(12u); append_nibble(0u); }
    reject_input(invalid);
    Probe coarse(mesh);
    coarse.set_facet(0, EnforcerBlockerType(3));
    const auto coarse_payload = coarse.serialize();
    reject_input(coarse_payload);
    const auto no_change_revision = selector.fill_region_revision();
    require(selector.apply_state_only_deserialize(unchanged) && !unchanged.ready() && selector.selected().empty() &&
        selector.geometry_snapshot() == geometry && selector.fill_region_revision() != no_change_revision &&
        selector.fill_region_topology_revision() == topology_revision,
        "successful no-change sync did not invalidate selection/content while preserving geometry");

    // Every mutable precondition is checked again at publication time.
    const auto reject_stale = [](Probe& target, Plan& stale) {
        const auto value = target.serialize();
        const auto nodes = target.geometry_snapshot();
        const auto selection = target.selected();
        const auto content_revision = target.fill_region_revision();
        const auto topology_revision = target.fill_region_topology_revision();
        const auto selection_revision = target.seed_fill_selection_revision();
        require(stale.ready() && !target.apply_state_only_deserialize(stale) && stale.ready(),
            "stale/foreign plan applied or was consumed on rejection");
        require(target.serialize() == value && target.geometry_snapshot() == nodes && target.selected() == selection &&
            target.fill_region_revision() == content_revision && target.fill_region_topology_revision() == topology_revision &&
            target.seed_fill_selection_revision() == selection_revision, "stale plan rejection changed the selector");
    };
    Probe left(mesh), right(mesh);
    require(left.import_source_facet_micro_cells_atomic({split}).success &&
        right.import_source_facet_micro_cells_atomic({split}).success, "stale plan split fixtures");
    require(left.fill_region_revision() == right.fill_region_revision() &&
        left.fill_region_topology_revision() == right.fill_region_topology_revision(), "foreign plan equal-version fixture");
    Plan foreign;
    require(left.prepare_state_only_deserialize(incoming, foreign), "foreign plan preparation");
    reject_stale(right, foreign);
    left.consume_pending_render_changed_source_facets(dirty);
    reject_stale(left, foreign); // Dirty queue changed without a paint/topology edit.
    Plan stale;
    require(right.prepare_state_only_deserialize(incoming, stale), "content stale plan preparation");
    right.set_facet(1, EnforcerBlockerType(1));
    reject_stale(right, stale);
    require(right.prepare_state_only_deserialize(incoming, stale), "topology stale plan preparation");
    right.set_facet(0, EnforcerBlockerType::NONE);
    reject_stale(right, stale);

    for (unsigned fault = 0u; fault < 3u; ++fault) {
        Probe corrupted(mesh);
        require(corrupted.import_source_facet_micro_cells_atomic({split}).success, "exact geometry validation fixture");
        corrupted.corrupt_split_geometry(fault);
        const auto nodes = corrupted.geometry_snapshot();
        const auto value = corrupted.serialize();
        Plan rejected;
        require(!corrupted.prepare_state_only_deserialize(incoming, rejected) && !rejected.ready() &&
            corrupted.geometry_snapshot() == nodes && corrupted.serialize() == value,
            "wrong source/child tuple/midpoint geometry was admitted or modified");
    }
    Probe deferred(mesh);
    require(deferred.defer_deserialize(incoming), "deferred state-only fixture");
    const auto deferred_geometry = deferred.geometry_snapshot();
    const auto deferred_revision = deferred.fill_region_revision();
    Plan unavailable;
    require(!deferred.prepare_state_only_deserialize(incoming, unavailable) && !unavailable.ready() &&
        deferred.has_deferred_state() && deferred.serialize() == incoming &&
        deferred.geometry_snapshot() == deferred_geometry && deferred.fill_region_revision() == deferred_revision,
        "state-only preparation materialized or changed deferred paint");

    selector.deserialize(coarse_payload, true); // The caller's exact fallback for a real topology change.
    require(selector.serialize() == coarse_payload && selector.fill_region_topology_revision() != topology_revision,
        "full topology fallback retained the old geometry revision");
    require_refresh_rejected(selector, graph);
}
static void check_isolated_state_only_sync(const TriangleMesh& mesh,
    const TriangleSelector::SourceFacetMicroCellImport& split) {
    using Plan = TriangleSelector::StateOnlySyncPlan;
    using Failure = TriangleSelector::StateOnlySyncFailure;
    Probe owner(mesh), recolored(mesh), foreign(mesh);
    require(owner.import_source_facet_micro_cells_atomic({split}).success &&
        foreign.import_source_facet_micro_cells_atomic({split}).success, "isolated state-only fixtures");
    recolored.deserialize(owner.serialize(), true);
    recolored.recolor_leaves_without_merging(0, EnforcerBlockerType(3));
    const auto incoming = recolored.serialize();
    const auto geometry = owner.geometry_snapshot();
    auto graph = topology_graph(owner, false);
    const auto graph_owner = graph.topology_owner;
    const auto topology_revision = owner.fill_region_topology_revision();
    auto snapshot = owner.make_isolated_state_only_selector();
    require(snapshot && owner.isolated_state_only_snapshot_current(*snapshot) &&
        Probe::isolated_state_only_storage_bytes(*snapshot) > 0u, "private state-only snapshot allocation");
    Plan plan;
    Failure failure = Failure::None;
    require(!snapshot->prepare_state_only_deserialize(incoming, plan, 16u << 20, &failure) &&
        !plan.ready() && failure == Failure::UnavailableGeometry,
        "incomplete snapshot was admitted or incorrectly classified as topology fallback");
    bool complete = false;
    size_t blocks = 0u;
    while (!complete) {
        require(owner.copy_isolated_state_only_snapshot_step(*snapshot, 64u, complete),
            "unchanged private snapshot capture rejected");
        require(++blocks < 1000u, "private snapshot capture did not converge");
    }
    require(blocks > 1u && owner.geometry_snapshot() == geometry,
        "private capture was not incremental or modified live geometry");
    require(snapshot->prepare_state_only_deserialize(incoming, plan, 16u << 20, &failure) &&
        plan.ready() && failure == Failure::None && plan.changed_leaf_count() == 4u,
        "private exact proof failed or omitted split-leaf recolors");
    const auto changes = plan.changed_leaf_count(), verified = plan.verified_node_count();
    require(!snapshot->prepare_state_only_deserialize(incoming, plan, 1u, &failure) &&
        failure == Failure::HostBudget && plan.ready() && plan.changed_leaf_count() == changes &&
        plan.verified_node_count() == verified,
        "host budget rejection destroyed a prior valid plan or became topology fallback");
    const auto foreign_before = foreign.serialize();
    require(!foreign.apply_state_only_deserialize(plan) && plan.ready() && foreign.serialize() == foreign_before,
        "worker plan was bound to a foreign selector instead of its original owner");
    require(owner.apply_state_only_deserialize(plan) && !plan.ready() && owner.serialize() == incoming &&
        owner.geometry_snapshot() == geometry && owner.fill_region_topology_revision() == topology_revision &&
        owner.refresh_fill_region_graph_states(graph) && graph.topology_owner == graph_owner,
        "worker plan publication changed geometry/CSR or failed its original owner");

    // Capture itself must stop before reading another block after any owner
    // mutation, including queue consumption and purely transient selections.
    for (unsigned fault = 0u; fault < 4u; ++fault) {
        Probe changed(mesh);
        require(changed.import_source_facet_micro_cells_atomic({split}).success, "stale capture fixture");
        auto partial = changed.make_isolated_state_only_selector();
        complete = false;
        require(changed.copy_isolated_state_only_snapshot_step(*partial, 64u, complete) && !complete,
            "stale capture did not start incrementally");
        if (fault == 0u) changed.set_facet(1, EnforcerBlockerType(1));
        else if (fault == 1u) {
            std::vector<int> dirty;
            changed.consume_pending_render_changed_source_facets(dirty);
        } else if (fault == 2u) changed.seed_fill_unselect_all_triangles();
        else changed.set_facet(0, EnforcerBlockerType::NONE);
        const auto before = changed.serialize();
        const auto nodes = changed.geometry_snapshot();
        require(!changed.copy_isolated_state_only_snapshot_step(*partial, 64u, complete) && !complete &&
            !changed.isolated_state_only_snapshot_current(*partial) && changed.serialize() == before &&
            changed.geometry_snapshot() == nodes,
            "stale capture read/published another block or changed its owner");
    }
    Probe selected(mesh);
    require(selected.import_source_facet_micro_cells_atomic({split}).success, "worker selection-stale fixture");
    auto captured = selected.make_isolated_state_only_selector();
    complete = false;
    while (!complete)
        require(selected.copy_isolated_state_only_snapshot_step(*captured, 64u, complete),
            "worker selection-stale capture");
    require(captured->prepare_state_only_deserialize(incoming, plan), "worker selection-stale exact proof");
    selected.seed_fill_unselect_all_triangles();
    const auto before = selected.serialize();
    const auto nodes = selected.geometry_snapshot();
    require(!selected.apply_state_only_deserialize(plan) && plan.ready() && selected.serialize() == before &&
        selected.geometry_snapshot() == nodes, "worker proof cleared a newer owner selection");

    // Changing which edge is split is a real topology change even when the
    // descriptor's split count stays one. It must admit the full fallback.
    TriangleSelector::TriangleSplittingData one_edge;
    one_edge.triangles_to_split.emplace_back(0, 0);
    one_edge.used_states[1] = true; one_edge.used_states[2] = true;
    const auto append_nibble = [&](unsigned value) {
        for (unsigned bit = 0u; bit < 4u; ++bit)
            one_edge.bitstream.push_back((value & (1u << bit)) != 0u);
    };
    append_nibble(1u); append_nibble(8u); append_nibble(4u);
    Probe alternate(mesh);
    alternate.deserialize(one_edge, false);
    one_edge.bitstream[2] = true; // special_side 0 -> 1, same split count and states.
    Plan mismatch;
    require(!alternate.prepare_state_only_deserialize(one_edge, mismatch, 16u << 20, &failure) &&
        !mismatch.ready() && failure == Failure::TopologyMismatch,
        "legal alternate split edge was misclassified as invalid geometry/input");
}
#include "FillBatchedConsumptionRegression.hpp"
int main() try {
    check_batched_fill_consumption();
    indexed_triangle_set its;
    its.vertices = {Vec3f(0,0,0), Vec3f(2,0,0), Vec3f(0,2,0), Vec3f(2,2,0), Vec3f(2,0,2),
                    Vec3f(8,0,0), Vec3f(9,0,0), Vec3f(8,1,0)};
    its.indices = {Vec3i32(0,1,2), Vec3i32(2,1,3), Vec3i32(3,1,4), Vec3i32(5,6,7)};
    TriangleMesh mesh(its); Probe selector(mesh);
    check_graph(selector);
    TriangleSelector::SourceFacetMicroCellImport split;
    split.facet_idx = 0; split.subdivision_level = 2;
    split.cell_states = {{Vec3f(4,1,1)/6.f, EnforcerBlockerType(2)},
        {Vec3f(1,4,1)/6.f, EnforcerBlockerType(0)}, {Vec3f(1,1,4)/6.f, EnforcerBlockerType(0)},
        {Vec3f(1,1,1)/3.f, EnforcerBlockerType(0)}};
    check_topology_cache(mesh, split);
    check_state_only_sync(mesh, split);
    check_isolated_state_only_sync(mesh, split);
    require(selector.import_source_facet_micro_cells_atomic({split}).success, "mixed red refinement fixture");
    check_graph(selector); // includes a subdivided/unsplit shared edge (T junction).
    TriangleSelector::FillRegionGraph gap;
    require(selector.build_fill_region_graph(-1.f, true, 16u << 20, gap), "gap graph");
    double area = 0; bool colored_neighbor = false;
    for (size_t i = 0; i < gap.facets.size(); ++i) {
        area += gap.areas[i]; colored_neighbor |= gap.neighbor_states[i] == 2u;
    }
    require(std::abs(area - 6.5) < 1e-5 && colored_neighbor, "gap local area/minimum adjacent color");
    const auto rev = selector.fill_region_revision(); selector.remap_states({1,3});
    require(selector.fill_region_revision() != rev, "filament remap failed to invalidate region cache");
    Probe prepared(mesh); const auto rev2 = selector.fill_region_revision();
    require(selector.replace_mutable_state_from(prepared) && selector.fill_region_revision() != rev2, "history swap failed to invalidate region cache");

    GpuPaintRegionEdit edit;
    const auto root = surface_paint_root_cell_key(5);
    SurfacePaintCellKey a, b, deep;
    require(surface_paint_child_cell_key(root, SurfacePaintChild::Corner0, a) &&
        surface_paint_child_cell_key(root, SurfacePaintChild::Corner1, b), "child keys");
    require(surface_paint_child_cell_key(b, SurfacePaintChild::Center, deep), "deep key");
    edit.cells = {{a, 2}, {deep, 64}, {surface_paint_root_cell_key(7), 0}};
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
    require(gpu_paint_build_region_segments(edit, 8, segments), "region segments");
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport report;
    for (const auto& segment : segments)
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 0, 8, wire, append, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "region wire admission");
    require(wire.roots.size() == 3 && wire.initial_frontier.size() == 2, "per-facet grouping/leaf preservation");
    auto overlap = edit; overlap.cells.push_back({root, 4});
    require(!gpu_paint_build_region_segments(overlap, 8, segments), "ancestor overlap accepted");
    overlap = edit; overlap.cells.push_back(edit.cells.front());
    require(!gpu_paint_build_region_segments(overlap, 8, segments), "duplicate assignment accepted");
    auto invalid = wire.roots.front(); invalid.bz = 128;
    require(!gpu_paint_region_root_valid(invalid), "invalid material accepted");
    auto mixed = segments.front(); mixed.operation = GpuPaintWorkingOperation::Brush;
    require(gpu_paint_append_persistent_hierarchy_working_wire(mixed, 0, 8, wire, append, report) !=
        GpuPaintPersistentHierarchyWorkingStatus::Success, "mixed brush/region wire accepted");
    GpuPaintStrokeQueue queue; GpuPaintQueuedStroke intent;
    intent.operation = GpuPaintOperationKind::GapFill; intent.cursor = TriangleSelector::SPHERE;
    GpuPaintStrokeBrushSample seed; seed.cursor_type = intent.cursor; seed.radius = 1; seed.dir = Vec3f::UnitZ();
    require(queue.begin(intent, seed), "region input acceptance"); queue.seal();
    require(queue.undo_waiting() && queue.pending.empty() && queue.redo_waiting(), "pending region undo/redo");
    require(!queue.pending.front()->samples.front().region, "redo retained a stale resolved region instead of intent");
    auto payload = std::make_shared<GpuPaintRegionEdit>(edit); seed.region = payload;
    const auto hash = gpu_paint_stroke_input_hash({seed}); payload->cells.back().target = 3;
    require(hash != gpu_paint_stroke_input_hash({seed}), "multi-color assignment missing from replay identity");
    std::cout << "PASS fill/CPU graph parity, topology reuse/identity, state-only sync, invalidation, canonical cells, region wire, queue history\n";
} catch (const std::exception& error) { std::cerr << "FAIL: " << error.what() << '\n'; return 1; }
