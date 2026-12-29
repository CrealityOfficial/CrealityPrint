#pragma once

#include "libslic3r/TriangleSelector.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

// The caller explicitly adopts this new paint value; approximation is not
// semantic equality with the source and may change small regions/connectivity.
namespace Slic3r::SurfacePaintLegacyApprox {

enum class Failure {
    None, InvalidInput, Malformed, UnsupportedState, Cancelled,
    NodeBudget, ScratchBudget, TimeBudget, PrecisionLimit
};

struct Progress {
    uint64_t completed_roots = 0, total_roots = 0;
    uint64_t source_nodes = 0, output_nodes = 0, work_units = 0, elapsed_ms = 0;
};

struct Options {
    double tolerance_mm = 0.05;
    uint16_t max_depth = 16;
    // Wire offsets are signed bit indices; one node needs at least four bits.
    // Actual capacities and reallocation overlap are bounded by the private
    // byte quota and live shared ledger, not an arbitrary logical-node count.
    uint64_t max_nodes = uint64_t(INT32_MAX) / 4u;
    uint64_t max_scratch_bytes = 256ull << 20;
    // Interactive conversion continues while work is progressing. Callers may
    // impose a wall deadline (including zero) for noninteractive/batch work.
    uint64_t max_time_ms = UINT64_MAX;
    std::function<bool()> cancelled;
    // Worker-thread notification. Work advances inside a root as well as at
    // root boundaries; consumers must not use this callback to mutate input.
    std::function<void(const Progress&)> progress;
    uint64_t progress_interval_ms = 100;
};

struct Metrics {
    // Logical conversion counts include roots later omitted as implicit default0.
    uint64_t source_nodes = 0, output_nodes = 0;
    uint64_t exact_nodes = 0, approximate_nodes = 0;
    uint64_t exact_roots = 0, approximate_roots = 0;
    uint64_t peak_scratch_bytes = 0, elapsed_ms = 0;
    uint16_t max_depth = 0;
    double max_approx_cell_mm = 0, mismatch_mm2 = 0;
    std::array<double, 256> per_state_loss_mm2{};
    std::string numeric_qualification;
};

struct AnnotationDeleter {
    uint64_t charged_bytes = 0;
    void operator()(TriangleSelector::TriangleSplittingData* data) const noexcept;
};

struct Result {
    Failure failure = Failure::None;
    std::string detail;
    // Keep this owner until the candidate is destroyed or adopted into Model.
    // Moving the annotation's vectors does not release its reservation early.
    std::unique_ptr<TriangleSelector::TriangleSplittingData, AnnotationDeleter> annotation;
    Metrics metrics;
    explicit operator bool() const { return failure == Failure::None && bool(annotation); }
};

const char* failure_name(Failure failure);
Result convert(const TriangleSelector::TriangleSplittingData& source,
               const indexed_triangle_set& mesh, const Transform3d& metric,
               const Options& options = {});

} // namespace Slic3r::SurfacePaintLegacyApprox
