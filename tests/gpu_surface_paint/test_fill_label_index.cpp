#include "slic3r/GUI/GpuSurfacePaint/Operations/FillLabelIndex.hpp"
#include <atomic>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>

using namespace Slic3r;
using namespace Slic3r::GUI;

namespace {
constexpr uint32_t no_node = std::numeric_limits<uint32_t>::max();

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

TriangleSelector::FillRegionGraph make_graph()
{
    TriangleSelector::FillRegionGraph graph;
    // Two connected color regions and an isolated leaf.
    graph.facets = {0, 1, 2, 3, 4, 5};
    graph.offsets = {0, 1, 3, 4, 5, 6, 6};
    graph.neighbors = {1, 0, 2, 1, 4, 3};
    graph.states = {2, 2, 2, 7, 7, 9};
    graph.topology_owner = std::make_shared<const uint8_t>(0u);
    graph.revision = 11u;
    graph.topology_revision = 3u;
    graph.validated_symmetric = true;
    return graph;
}

const std::vector<uint32_t> valid_labels{0, 0, 0, 3, 3, 5};

void check_complete_index_and_input_ownership()
{
    const auto graph = make_graph();
    const auto labels = valid_labels;
    const auto* facets_data = graph.facets.data();
    const auto* neighbors_data = graph.neighbors.data();
    const auto* states_data = graph.states.data();
    const auto* labels_data = labels.data();
    const auto topology_owner = graph.topology_owner;
    std::vector<uint32_t> heads, next;
    // Existing caller-owned outputs are outside index_byte_budget. Keeping them
    // live also exercises private construction followed by one successful swap.
    heads.reserve(64u); heads.push_back(71u);
    next.reserve(64u); next.push_back(72u);
    GpuPaintFillLabelIndexReport report;
    std::atomic<uint64_t> working_bytes{99u};
    constexpr uint64_t budget = 128u;
    require(gpu_paint_validate_fill_labels_and_build_index(
        graph, labels, budget, heads, next, report, nullptr, &working_bytes),
        "valid readback labels did not produce an index");
    require(report.labels_validated && report.nodes_validated == labels.size() &&
        report.edges_validated == graph.neighbors.size(),
        "strict validation did not visit every node and edge");
    require(heads == std::vector<uint32_t>({2, no_node, no_node, 4, no_node, 5}) &&
        next == std::vector<uint32_t>({no_node, 0, 1, no_node, 3, no_node}),
        "component linked lists lost, duplicated, or crossed leaves");
    require(report.retained_host_bytes ==
        uint64_t(heads.capacity() + next.capacity()) * sizeof(uint32_t) &&
        report.retained_host_bytes <= budget && working_bytes.load() == 0u,
        "successful worker index ownership/capacity accounting is incorrect");
    require(graph.facets.data() == facets_data && graph.neighbors.data() == neighbors_data &&
        graph.states.data() == states_data && labels.data() == labels_data &&
        graph.topology_owner == topology_owner && labels == valid_labels &&
        graph.states == std::vector<uint32_t>({2, 2, 2, 7, 7, 9}),
        "validation replaced or modified its immutable input ownership");
}

void require_atomic_failure(const TriangleSelector::FillRegionGraph& graph,
    const std::vector<uint32_t>& labels, uint64_t budget,
    const std::atomic<bool>* cancelled = nullptr)
{
    std::vector<uint32_t> heads{17u, 18u}, next{21u, 22u};
    heads.reserve(32u); next.reserve(48u);
    const auto* heads_data = heads.data();
    const auto* next_data = next.data();
    const auto heads_capacity = heads.capacity(), next_capacity = next.capacity();
    GpuPaintFillLabelIndexReport report;
    std::atomic<uint64_t> working_bytes{99u};
    require(!gpu_paint_validate_fill_labels_and_build_index(
        graph, labels, budget, heads, next, report, cancelled, &working_bytes),
        "invalid/cancelled/unadmitted readback was accepted");
    require(!report.labels_validated && working_bytes.load() == 0u,
        "failure qualified labels or retained temporary worker accounting");
    require(heads == std::vector<uint32_t>({17u, 18u}) &&
        next == std::vector<uint32_t>({21u, 22u}) &&
        heads.data() == heads_data && next.data() == next_data &&
        heads.capacity() == heads_capacity && next.capacity() == next_capacity,
        "failed preparation partially published or replaced prior index arrays");
}

void check_labels_fail_atomically()
{
    const auto graph = make_graph();
    auto labels = valid_labels;
    labels.pop_back();
    require_atomic_failure(graph, labels, 4096u);
    labels = valid_labels;
    labels.push_back(6u);
    require_atomic_failure(graph, labels, 4096u);
    labels = valid_labels;
    labels[0] = no_node;
    require_atomic_failure(graph, labels, 4096u);
    labels = valid_labels;
    labels[2] = 1u; // The label points at another non-root label.
    require_atomic_failure(graph, labels, 4096u);
    labels = valid_labels;
    labels[2] = 2u; // A valid root ID, but it splits a same-color edge.
    require_atomic_failure(graph, labels, 4096u);
}

void check_graph_ranges_fail_atomically()
{
    auto graph = make_graph();
    graph.states.pop_back();
    require_atomic_failure(graph, valid_labels, 4096u);
    graph = make_graph();
    graph.offsets.pop_back();
    require_atomic_failure(graph, valid_labels, 4096u);
    graph = make_graph();
    graph.offsets.front() = 1u;
    require_atomic_failure(graph, valid_labels, 4096u);
    graph = make_graph();
    graph.offsets.back() = uint32_t(graph.neighbors.size() - 1u);
    require_atomic_failure(graph, valid_labels, 4096u);
    graph = make_graph();
    graph.offsets[2] = 0u;
    require_atomic_failure(graph, valid_labels, 4096u);
    graph = make_graph();
    graph.neighbors[1] = uint32_t(graph.facets.size());
    require_atomic_failure(graph, valid_labels, 4096u);
    graph = make_graph();
    std::swap(graph.neighbors[1], graph.neighbors[2]);
    require_atomic_failure(graph, valid_labels, 4096u);
}

void check_budget_and_cancellation()
{
    const auto graph = make_graph();
    // Even an allocator with excess reserve capacity needs at least 48 bytes.
    require_atomic_failure(graph, valid_labels, 47u);
    std::atomic<bool> cancelled{true};
    require_atomic_failure(graph, valid_labels, 4096u, &cancelled);
    std::vector<uint32_t> heads, next;
    GpuPaintFillLabelIndexReport report;
    cancelled.store(false);
    require(gpu_paint_validate_fill_labels_and_build_index(
        graph, valid_labels, 4096u, heads, next, report, &cancelled),
        "a prior cancelled attempt poisoned a fresh valid preparation");
    require(report.labels_validated && heads.size() == valid_labels.size() &&
        next.size() == valid_labels.size(), "retry did not publish a complete index");
}

void check_output_aliases_are_rejected()
{
    auto graph = make_graph();
    auto labels = valid_labels;
    std::vector<uint32_t> output{73u, 74u};
    GpuPaintFillLabelIndexReport report;
    require(!gpu_paint_validate_fill_labels_and_build_index(
        graph, labels, 4096u, output, output, report) &&
        output == std::vector<uint32_t>({73u, 74u}) && !report.labels_validated,
        "aliased index outputs were partially published");
    require(!gpu_paint_validate_fill_labels_and_build_index(
        graph, labels, 4096u, labels, output, report) &&
        labels == valid_labels && output == std::vector<uint32_t>({73u, 74u}),
        "an index output replaced the immutable label input");
    const auto original_states = graph.states;
    require(!gpu_paint_validate_fill_labels_and_build_index(
        graph, labels, 4096u, graph.states, output, report) &&
        graph.states == original_states && output == std::vector<uint32_t>({73u, 74u}),
        "an index output replaced graph input storage");
    graph.neighbor_states = {9u};
    require(!gpu_paint_validate_fill_labels_and_build_index(
        graph, labels, 4096u, graph.neighbor_states, output, report) &&
        graph.neighbor_states == std::vector<uint32_t>({9u}) &&
        output == std::vector<uint32_t>({73u, 74u}),
        "an index output replaced other graph-owned input storage");
}
} // namespace

int main()
{
    try {
        check_complete_index_and_input_ownership();
        check_labels_fail_atomically();
        check_graph_ranges_fail_atomically();
        check_budget_and_cancellation();
        check_output_aliases_are_rejected();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "fill label/index CPU regressions passed\n";
    return 0;
}
