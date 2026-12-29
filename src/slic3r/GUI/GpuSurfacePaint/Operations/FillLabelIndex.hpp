#ifndef slic3r_GUI_GpuPaintFillLabelIndex_hpp_
#define slic3r_GUI_GpuPaintFillLabelIndex_hpp_

#include "libslic3r/TriangleSelector.hpp"
#include <atomic>
#include <cstdint>
#include <vector>

namespace Slic3r::GUI {
struct GpuPaintFillLabelIndexReport {
    const char* reason = "not_started";
    uint64_t validation_index_us = 0;
    uint64_t retained_host_bytes = 0;
    uint64_t nodes_validated = 0;
    uint64_t edges_validated = 0;
    bool labels_validated = false;
};

// Pure CPU helpers. The caller strongly owns immutable graph/labels for the
// whole call. These validate label roots and every same-state edge; they do not
// replace the graph builder's symmetry/provenance qualification.
bool gpu_paint_validate_fill_labels(const TriangleSelector::FillRegionGraph& graph,
    const std::vector<uint32_t>& labels, const char*& reason,
    const std::atomic<bool>* cancel = nullptr);

// Builds both arrays privately during the validation traversal. Failure or
// cancellation leaves both outputs unchanged. index_byte_budget covers only
// the two NEW arrays' capacities; inputs and existing outputs are caller-owned
// and must be budgeted separately. working_bytes is an optional helper-owned
// counter (not a delta against a caller base): it reports private capacities and
// is zero on return. Successful output capacity is in retained_host_bytes.
// Cancellation is checked during initialization and at least every 4096 nodes
// or 1024 edges. Allocation itself has no hard cancellation/time bound.
bool gpu_paint_validate_fill_labels_and_build_index(
    const TriangleSelector::FillRegionGraph& graph, const std::vector<uint32_t>& labels,
    uint64_t index_byte_budget, std::vector<uint32_t>& heads, std::vector<uint32_t>& next,
    GpuPaintFillLabelIndexReport& report, const std::atomic<bool>* cancel = nullptr,
    std::atomic<uint64_t>* working_bytes = nullptr);
} // namespace Slic3r::GUI
#endif
