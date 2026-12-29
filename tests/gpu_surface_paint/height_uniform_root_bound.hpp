// Test-only conditional proof utility; no application entry point or producer.
#pragma once
#include "slic3r/GUI/GpuSurfacePaint/Operations/HeightRange.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace Slic3r::GUI {
enum class GpuPaintHeightBoundStatus : uint8_t {
    Complete, UnknownQualification, UnknownBaseline, InvalidInput, Stopped, ArithmeticOverflow
};
// Caller assumption, NOT a validated business-input certificate. This core
// cannot establish actual source/transform/clip/region/history/revision binding.
enum class GpuPaintHeightBoundHistory : uint8_t {
    Unestablished, SingleRetainedHeightFromThisBaseline
};
struct GpuPaintHeightBoundLimits {
    uint64_t max_cell_visits = 0u;
    bool (*stop)(void*) noexcept = nullptr; // caller cancellation or wall deadline
    void* stop_context = nullptr;
};
struct GpuPaintHeightUniformRootBound {
    GpuPaintHeightBoundStatus status = GpuPaintHeightBoundStatus::InvalidInput;
    uint64_t mixed_lower_bound = 0u;
    uint64_t visited_cells = 0u;
    uint64_t unresolved_terminals = 0u;
    uint32_t peak_stack_frames = 0u;
    // Always conditional/planned. Neither field can be promoted by this API.
    bool accepted_input_verified = false;
    bool production_work_soundness_verified = false;
};
inline GpuPaintHeightUniformRootBound gpu_paint_height_uniform_root_mixed_lower_bound(
    const SurfacePaintSparseStructuralSnapshotReceipt& baseline, uint32_t source_facet_count,
    const GpuPaintPersistentHierarchyWorkingSegment::HeightRoot& compact,
    const GpuPaintSparseFixedPointContract& fp, const GpuPaintSparseCoverageContract& coverage,
    uint32_t target, GpuPaintHeightBoundHistory history, const GpuPaintHeightBoundLimits& limits)
{
    GpuPaintHeightUniformRootBound report;
    int exponent = 0;
    const bool power_of_two_quantum = std::isfinite(fp.quantum_world) &&
        fp.quantum_world > 0. && std::frexp(fp.quantum_world, &exponent) == .5;
    // valid() is necessary but not Height-specific: coverage.valid() alone
    // does not bound coverage_radius_q before WORK's signed conversion.
    if (!baseline.valid() || source_facet_count == 0u || compact.facet_id >= source_facet_count ||
        !surface_paint_state_code_is_valid(target) || !fp.valid() || !coverage.valid(fp) ||
        !power_of_two_quantum || fp.relation_dimensions != 3u || fp.brush_end_q != 0 ||
        fp.inside_proof_enabled != 1u || fp.max_lod > 16u ||
        coverage.coverage_radius_q > uint32_t(kGpuPaintSparseFixedPointCoordinateLimit) ||
        fp.inside_radius_q > coverage.coverage_radius_q || coverage.coverage_radius_q > fp.outside_radius_q ||
        limits.max_cell_visits == 0u)
        return report;
    if (history != GpuPaintHeightBoundHistory::SingleRetainedHeightFromThisBaseline) {
        report.status = GpuPaintHeightBoundStatus::UnknownQualification; return report;
    }
    GpuPaintSparseFixedPointRootGpuRecord root;
    root.facet_id = compact.facet_id; root.az = compact.az; root.bz = compact.bz; root.cz = compact.cz;
    if (!gpu_paint_sparse_fixed_point_root_is_valid(root)) return report;
    SurfacePaintState old = SurfacePaintState::Invalid;
    const auto root_key = surface_paint_root_cell_key(root.facet_id); // absolute level0
    if (limits.stop && limits.stop(limits.stop_context)) {
        report.status = GpuPaintHeightBoundStatus::Stopped; return report;
    }
    const auto hierarchy = baseline.hierarchy_shared(); // share existing owner; no clone
    if (!hierarchy->resolve_visible_state(root_key, old) || !surface_paint_state_is_valid(old)) {
        report.status = GpuPaintHeightBoundStatus::UnknownBaseline; return report;
    }
    if (limits.stop && limits.stop(limits.stop_context)) {
        report.status = GpuPaintHeightBoundStatus::Stopped; return report;
    }
    if (uint32_t(old) == target) { report.status = GpuPaintHeightBoundStatus::Complete; return report; }

    enum class Phase : uint8_t { Enter, Children, Done };
    struct Frame {
        SurfacePaintCellKey key;
        uint64_t mixed = 0u;
        uint8_t mask = 0u, next_child = 0u;
        Phase phase = Phase::Enter;
    };
    std::array<Frame, 17u> stack{};
    static_assert(sizeof(stack) <= 64u * 1024u);
    stack[0].key = root_key;
    size_t depth = 0u;
    report.peak_stack_frames = 1u;
    const int64_t ri = fp.inside_radius_q, ro = fp.outside_radius_q;
    const int64_t radius = coverage.coverage_radius_q, epsilon = fp.precision_edge_limit_q;
    const auto add_checked = [](uint64_t& value, uint64_t addition) {
        if (addition > std::numeric_limits<uint64_t>::max() - value) return false;
        value += addition; return true;
    };
    for (;;) {
        if (limits.stop && limits.stop(limits.stop_context)) {
            report.status = GpuPaintHeightBoundStatus::Stopped; return report;
        }
        auto& frame = stack[depth];
        if (frame.phase == Phase::Enter) {
            if (report.visited_cells >= limits.max_cell_visits) {
                report.status = GpuPaintHeightBoundStatus::Stopped; return report;
            }
            ++report.visited_cells; // max checked first; cannot wrap
            GpuPaintSparseFixedPointTriangle triangle;
            if (!gpu_paint_sparse_fixed_point_cell_triangle(root, frame.key, triangle)) return report;
            const int64_t lo = std::min({triangle.vertices[0][2], triangle.vertices[1][2], triangle.vertices[2][2]});
            const int64_t hi = std::max({triangle.vertices[0][2], triangle.vertices[1][2], triangle.vertices[2][2]});
            if (hi < -ro || lo > ro) { frame.mask = 1u; frame.phase = Phase::Done; }
            else if (lo >= -ri && hi <= ri) { frame.mask = 2u; frame.phase = Phase::Done; }
            else {
                const bool forced_split = frame.key.level < fp.max_lod && hi-lo > epsilon &&
                    !(lo >= -radius-epsilon && hi <= radius+epsilon) &&
                    !(hi <= -radius+epsilon || lo >= radius-epsilon);
                if (forced_split) frame.phase = Phase::Children;
                else {
                    if (!add_checked(report.unresolved_terminals, 1u)) {
                        report.status = GpuPaintHeightBoundStatus::ArithmeticOverflow; return report;
                    }
                    frame.phase = Phase::Done; // unknown mask0, never inferred old color
                }
            }
        }
        if (frame.phase == Phase::Children) {
            if (frame.next_child < 4u) {
                if (depth+1u >= stack.size()) return report;
                SurfacePaintCellKey child;
                if (!surface_paint_child_cell_key(frame.key, static_cast<SurfacePaintChild>(frame.next_child), child))
                    return report;
                ++frame.next_child;
                stack[++depth] = Frame{}; stack[depth].key = child;
                report.peak_stack_frames = std::max(report.peak_stack_frames, uint32_t(depth+1u));
                continue;
            }
            if (frame.mask == 3u && !add_checked(frame.mixed, 1u)) {
                report.status = GpuPaintHeightBoundStatus::ArithmeticOverflow; return report;
            }
            frame.phase = Phase::Done;
        }
        if (frame.phase == Phase::Done) {
            if (depth == 0u) {
                report.mixed_lower_bound = frame.mixed;
                report.status = GpuPaintHeightBoundStatus::Complete; return report;
            }
            const uint8_t mask = frame.mask;
            const uint64_t mixed = frame.mixed;
            auto& parent = stack[--depth]; parent.mask |= mask;
            if (!add_checked(parent.mixed, mixed)) {
                report.status = GpuPaintHeightBoundStatus::ArithmeticOverflow; return report;
            }
        }
    }
}
} // namespace Slic3r::GUI
