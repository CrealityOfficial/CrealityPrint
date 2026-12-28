#include "FillLabelIndex.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include <algorithm>
#include <limits>
#include <new>

namespace Slic3r::GUI {
namespace {
bool cancelled(const std::atomic<bool>* cancel)
{
    return cancel != nullptr && cancel->load(std::memory_order_acquire);
}

bool label_input_shape(const TriangleSelector::FillRegionGraph& graph,
    const std::vector<uint32_t>& labels, const char*& reason)
{
    const size_t count = graph.facets.size();
    if (count == 0u || count >= UINT32_MAX || labels.size() != count ||
        graph.offsets.size() != count + 1u || graph.offsets.front() != 0u ||
        graph.offsets.back() != graph.neighbors.size() ||
        (!graph.states.empty() && graph.states.size() != count)) {
        reason = "invalid_graph";
        return false;
    }
    return true;
}

// One traversal supplies the strict standalone validator and the worker's
// combined validation/index path. No result becomes visible before it ends.
bool validate_labels(const TriangleSelector::FillRegionGraph& graph,
    const std::vector<uint32_t>& labels, const char*& reason,
    const std::atomic<bool>* cancel, std::vector<uint32_t>* heads,
    std::vector<uint32_t>* next, GpuPaintFillLabelIndexReport* report)
{
    if (!label_input_shape(graph, labels, reason)) return false;
    uint64_t edge_work = 0;
    for (size_t i = 0; i < labels.size(); ++i) {
        if ((i & 4095u) == 0u && cancelled(cancel)) {
            reason = "cancelled";
            return false;
        }
        const uint32_t root = labels[i];
        if (root > i || labels[root] != root) {
            reason = "invalid_labels";
            return false;
        }
        if (graph.offsets[i] > graph.offsets[i + 1u] ||
            graph.offsets[i + 1u] > graph.neighbors.size()) {
            reason = "invalid_graph";
            return false;
        }
        // Both remain private if a later edge/node fails.
        if (heads != nullptr) {
            next->push_back((*heads)[root]);
            (*heads)[root] = uint32_t(i);
        }
        for (uint32_t e = graph.offsets[i]; e < graph.offsets[i + 1u]; ++e) {
            if ((edge_work++ & 1023u) == 0u && cancelled(cancel)) {
                reason = "cancelled";
                return false;
            }
            const uint32_t neighbor = graph.neighbors[e];
            if (neighbor >= labels.size()) {
                reason = "invalid_neighbor";
                return false;
            }
            if (e > graph.offsets[i] && graph.neighbors[e - 1u] > neighbor) {
                reason = "unsorted_graph";
                return false;
            }
            if ((graph.states.empty() || graph.states[i] == graph.states[neighbor]) &&
                labels[i] != labels[neighbor]) {
                reason = "incomplete_components";
                return false;
            }
            if (report != nullptr) ++report->edges_validated;
        }
        if (report != nullptr) ++report->nodes_validated;
    }
    if (cancelled(cancel)) {
        reason = "cancelled";
        return false;
    }
    reason = "complete";
    return true;
}
} // namespace

bool gpu_paint_validate_fill_labels(const TriangleSelector::FillRegionGraph& graph,
    const std::vector<uint32_t>& labels, const char*& reason,
    const std::atomic<bool>* cancel)
{
    return validate_labels(graph, labels, reason, cancel, nullptr, nullptr, nullptr);
}

bool gpu_paint_validate_fill_labels_and_build_index(
    const TriangleSelector::FillRegionGraph& graph, const std::vector<uint32_t>& labels,
    uint64_t index_byte_budget, std::vector<uint32_t>& heads, std::vector<uint32_t>& next,
    GpuPaintFillLabelIndexReport& report, const std::atomic<bool>* cancel,
    std::atomic<uint64_t>* working_bytes)
{
    report = {};
    struct AccountingScope {
        GpuPaintFillLabelIndexReport& report;
        std::atomic<uint64_t>* bytes;
        uint64_t started = PaintProfiling::timestamp_us();
        ~AccountingScope() {
            report.validation_index_us = PaintProfiling::timestamp_us() - started;
            if (bytes != nullptr) bytes->store(0u, std::memory_order_relaxed);
        }
    } accounting{report, working_bytes};
    if (working_bytes != nullptr) working_bytes->store(0u, std::memory_order_relaxed);
    if (cancelled(cancel)) { report.reason = "cancelled"; return false; }
    const auto aliases_input = [&](const std::vector<uint32_t>& output) {
        return &output == &labels || &output == &graph.offsets ||
            &output == &graph.neighbors || &output == &graph.states ||
            &output == &graph.neighbor_states;
    };
    if (&heads == &next || aliases_input(heads) || aliases_input(next)) {
        report.reason = "invalid_index_outputs";
        return false;
    }
    if (!label_input_shape(graph, labels, report.reason)) return false;
    const uint64_t count = labels.size();
    if (count * 2u * sizeof(uint32_t) > index_byte_budget) {
        report.reason = "index_budget";
        return false;
    }
    try {
        std::vector<uint32_t> private_heads, private_next;
        const auto account = [&] {
            const uint64_t bytes = (uint64_t(private_heads.capacity()) +
                uint64_t(private_next.capacity())) * sizeof(uint32_t);
            if (working_bytes != nullptr) working_bytes->store(bytes, std::memory_order_relaxed);
            return bytes;
        };
        private_heads.reserve(size_t(count));
        if (account() > index_byte_budget) { report.reason = "index_budget"; return false; }
        if (cancelled(cancel)) { report.reason = "cancelled"; return false; }
        private_next.reserve(size_t(count));
        if (account() > index_byte_budget) { report.reason = "index_budget"; return false; }
        while (private_heads.size() < count) {
            if (cancelled(cancel)) { report.reason = "cancelled"; return false; }
            const size_t nodes = std::min<size_t>(65536u, size_t(count) - private_heads.size());
            private_heads.insert(private_heads.end(), nodes, UINT32_MAX);
        }
        if (!validate_labels(graph, labels, report.reason, cancel,
                &private_heads, &private_next, &report))
            return false;
        report.retained_host_bytes = account();
        // Standard-allocator vector swaps do not throw. The worker publishes
        // its owner only after return; no GUI reader observes partial arrays.
        heads.swap(private_heads);
        next.swap(private_next);
        report.labels_validated = true;
        report.reason = "complete";
        return true;
    } catch (const std::bad_alloc&) {
        report.reason = "host_allocation";
        return false;
    }
}
} // namespace Slic3r::GUI
