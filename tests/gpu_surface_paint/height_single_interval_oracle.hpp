// Test-only, conditional oracle for a clean Uniform B and one retained Height.
// Does not produce a Page, authenticate a wire, or certify a native execution.
#pragma once
#include "slic3r/GUI/GpuSurfacePaint/Operations/HeightRange.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace Slic3r::GUI {
enum class HeightSingleIntervalOracleStatus : uint8_t {
    Unknown, Complete, ErrorPrecision, Stopped, Invalid
};
struct HeightSingleIntervalOracleLimits {
    uint64_t max_cell_visits = 0u;
    uint32_t max_root_nodes = 0u;
    size_t max_root_words = 0u;
    bool (*stop)(void*) noexcept = nullptr;
    void* stop_context = nullptr;
};
struct HeightSingleIntervalOracleResult {
    HeightSingleIntervalOracleStatus status = HeightSingleIntervalOracleStatus::Unknown;
    // Canonical semantic M is not automatically the raw physical Page G.
    uint64_t canonical_mixed_count = 0u;
    uint64_t raw_refinement_branches = 0u;
    uint64_t visited_cells = 0u;
    uint32_t peak_stack_frames = 0u;
    uint32_t root_coverage_mask = 0u, root_coverage_lower_u16 = 0u;
    uint32_t root_token = std::numeric_limits<uint32_t>::max();
    SurfacePaintHostVector<uint32_t> token_words;
    bool accepted_input_verified = false;
    bool production_work_soundness_verified = false;
    bool strict_scale_qualified = false;
};
// max_root_nodes bounds the unfolded logical evaluation tree, including leaves.
// A caller sharing the 2M qualification budget must pass its actual remainder.
// Returned allocation owners must be destroyed in their acquiring CPU scope,
// or that scope must close before the result is published to another lifetime.
// Only clean Uniform B + one retained Height interval is the conditional domain.
// coverage_wire is the existing 64-byte WORK record, not an invented contract.
// The caller's source/history/receipt/native identity is never certified here.
// B alone cannot prove old coverage bits are zero or retained history complete.
inline HeightSingleIntervalOracleResult oracle_height_uniform_root(
    const GpuPaintPersistentHierarchyWorkingSegment::HeightRoot& compact,
    const GpuPaintSparseFixedPointContract& fp,
    const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord& wire,
    SurfacePaintState baseline, uint32_t target,
    const HeightSingleIntervalOracleLimits& limits) noexcept
{
    constexpr uint32_t branch_bit = 0x80000000u;
    constexpr uint32_t invalid_token = std::numeric_limits<uint32_t>::max();
    constexpr uint64_t cell_limit = 2'000'000u;
    constexpr uint32_t node_limit = 262144u;
    constexpr size_t word_limit = 1048576u;
    HeightSingleIntervalOracleResult result;
    result.status = HeightSingleIntervalOracleStatus::Invalid;
    int exponent = 0;
    const bool power_of_two = std::isfinite(fp.quantum_world) &&
        fp.quantum_world > 0. && std::frexp(fp.quantum_world, &exponent) == .5;
    const uint32_t old = uint32_t(baseline);
    if (!surface_paint_state_code_is_valid(old) ||
        !surface_paint_state_code_is_valid(target) ||
        !fp.valid() || !power_of_two || fp.relation_dimensions != 3u ||
        fp.brush_end_q != 0 || fp.inside_proof_enabled != 1u || fp.max_lod > 16u ||
        wire.relation_dimensions != fp.relation_dimensions ||
        wire.brush_end_q != fp.brush_end_q || wire.inside_radius_q != fp.inside_radius_q ||
        wire.outside_radius_q != fp.outside_radius_q ||
        wire.precision_edge_limit_q != fp.precision_edge_limit_q ||
        wire.max_lod != fp.max_lod || wire.inside_proof_enabled != fp.inside_proof_enabled ||
        wire.operation != uint32_t(GpuPaintWorkingOperation::HeightRange) ||
        wire.target_state != target || wire.reserved2 != 0u ||
        wire.sample_count != 16u || wire.error_bound_u16 != 16384u ||
        wire.categorical_threshold_u16 != 32768u || wire.root_count == 0u ||
        uint64_t(wire.root_offset) + wire.root_count > kGpuPaintPersistentHierarchyWorkingMaxRoots ||
        compact.facet_id >= kGpuPaintPersistentHierarchyWorkingMaxRoots ||
        wire.coverage_radius_q == 0u ||
        wire.coverage_radius_q > uint32_t(kGpuPaintSparseFixedPointCoordinateLimit) ||
        fp.inside_radius_q > wire.coverage_radius_q || wire.coverage_radius_q > fp.outside_radius_q ||
        limits.max_cell_visits == 0u || limits.max_cell_visits > cell_limit ||
        limits.max_root_nodes == 0u || limits.max_root_nodes > node_limit ||
        limits.max_root_words == 0u || limits.max_root_words > word_limit)
        return result;
    GpuPaintSparseFixedPointRootGpuRecord root;
    root.facet_id = compact.facet_id;
    root.az = compact.az; root.bz = compact.bz; root.cz = compact.cz;
    if (!gpu_paint_sparse_fixed_point_root_is_valid(root)) return result;

    const auto stopped = [&]() noexcept {
        return limits.stop && limits.stop(limits.stop_context);
    };
    if (stopped()) { result.status = HeightSingleIntervalOracleStatus::Stopped; return result; }
    // Normal first-submission clean Uniform seed: WORK's target-state early exit.
    // A FULL_REPLAY starting at the target is not a raw-structure claim of this API.
    if (old == target) {
        result.root_token = target;
        result.status = HeightSingleIntervalOracleStatus::Complete;
        return result;
    }

    enum class Phase : uint8_t { Enter, Children, Done };
    struct Frame {
        SurfacePaintCellKey key;
        uint64_t canonical = 0u, raw = 0u;
        size_t mark = 0u;
        uint32_t token = std::numeric_limits<uint32_t>::max();
        uint32_t first_state = std::numeric_limits<uint32_t>::max();
        uint8_t next_child = 0u;
        bool uniform_children = true;
        Phase phase = Phase::Enter;
    };
    std::array<Frame, 17u> stack{};
    static_assert(sizeof(stack) <= 64u * 1024u);
    stack[0].key = surface_paint_root_cell_key(root.facet_id);
    size_t depth = 0u;
    result.peak_stack_frames = 1u;
    const int64_t ri = fp.inside_radius_q, ro = fp.outside_radius_q;
    const int64_t radius = wire.coverage_radius_q, epsilon = fp.precision_edge_limit_q;
    const auto add = [](uint64_t& value, uint64_t amount) noexcept {
        if (amount > std::numeric_limits<uint64_t>::max() - value) return false;
        value += amount; return true;
    };
    // The exact WORK pattern1/sample16 weights. No world-space recomputation.
    constexpr uint8_t weights[16][3] = {
        {2,3,3},{4,2,2},{2,4,2},{2,2,4},{4,3,1},{4,1,3},{3,4,1},{3,1,4},
        {1,4,3},{1,3,4},{5,2,1},{5,1,2},{2,5,1},{2,1,5},{1,5,2},{1,2,5}};
    try {
        SurfacePaintHostVector<uint32_t> words; // exclusively private candidate
        for (;;) {
            if (stopped()) { result.status = HeightSingleIntervalOracleStatus::Stopped; return result; }
            auto& frame = stack[depth];
            if (frame.phase == Phase::Enter) {
                if (result.visited_cells >= limits.max_cell_visits ||
                    result.visited_cells >= limits.max_root_nodes) {
                    result.status = HeightSingleIntervalOracleStatus::Stopped; return result;
                }
                ++result.visited_cells;
                GpuPaintSparseFixedPointTriangle triangle;
                if (!gpu_paint_sparse_fixed_point_cell_triangle(root, frame.key, triangle)) return result;
                const int64_t a = triangle.vertices[0][2], b = triangle.vertices[1][2], c = triangle.vertices[2][2];
                const int64_t lo = std::min({a,b,c}), hi = std::max({a,b,c});
                if (hi < -ro || lo > ro) { frame.token = old; frame.phase = Phase::Done; }
                else if (lo >= -ri && hi <= ri) { frame.token = target; frame.phase = Phase::Done; }
                else {
                    uint32_t mask = 0u, inside = 0u;
                    for (uint32_t i = 0u; i < 16u; ++i) {
                        // Signed integer /8 truncates toward zero, including negative odd sums.
                        const int64_t z = (weights[i][0]*a + weights[i][1]*b + weights[i][2]*c) / 8;
                        if (z >= -radius && z <= radius) { mask |= uint32_t(1u) << i; ++inside; }
                    }
                    const uint32_t coverage = (inside * 65535u + 8u) / 16u;
                    const uint32_t lower = coverage > wire.error_bound_u16 ?
                        coverage - wire.error_bound_u16 : 0u;
                    if (depth == 0u) {
                        result.root_coverage_mask = mask;
                        result.root_coverage_lower_u16 = lower;
                    }
                    const bool painted = lower >= wire.categorical_threshold_u16;
                    const bool precise = hi-lo <= epsilon || (painted ?
                        lo >= -radius-epsilon && hi <= radius+epsilon :
                        hi <= -radius+epsilon || lo >= radius-epsilon);
                    if (precise) { frame.token = painted ? target : old; frame.phase = Phase::Done; }
                    else {
                        if (frame.key.level >= fp.max_lod) {
                            result.status = HeightSingleIntervalOracleStatus::ErrorPrecision; return result;
                        }
                        if (words.size() > limits.max_root_words || limits.max_root_words - words.size() < 4u) {
                            result.status = HeightSingleIntervalOracleStatus::Stopped; return result;
                        }
                        if (words.capacity() == 0u) words.reserve(limits.max_root_words);
                        if (words.capacity() > limits.max_root_words) {
                            result.status = HeightSingleIntervalOracleStatus::Stopped; return result;
                        }
                        frame.mark = words.size();
                        words.resize(words.size() + 4u, 0u);
                        frame.canonical = 1u; frame.raw = 1u;
                        frame.phase = Phase::Children;
                    }
                }
            }
            if (frame.phase == Phase::Children) {
                if (frame.next_child < 4u) {
                    if (depth+1u >= stack.size()) return result;
                    SurfacePaintCellKey child;
                    if (!surface_paint_child_cell_key(frame.key,
                            static_cast<SurfacePaintChild>(frame.next_child), child)) return result;
                    ++frame.next_child;
                    stack[++depth] = Frame{}; stack[depth].key = child;
                    result.peak_stack_frames = std::max(result.peak_stack_frames, uint32_t(depth+1u));
                    continue;
                }
                if (frame.uniform_children) {
                    words.resize(frame.mark);
                    frame.token = frame.first_state; frame.canonical = 0u;
                } else {
                    frame.token = branch_bit | uint32_t(frame.mark / 4u);
                }
                frame.phase = Phase::Done;
            }
            if (frame.phase == Phase::Done) {
                if (depth == 0u) {
                    // Drop unused private capacity if the entire root folded.
                    if (words.empty()) SurfacePaintHostVector<uint32_t>().swap(words);
                    result.token_words = std::move(words);
                    result.root_token = frame.token;
                    result.canonical_mixed_count = frame.canonical;
                    result.raw_refinement_branches = frame.raw;
                    result.status = HeightSingleIntervalOracleStatus::Complete;
                    return result;
                }
                const auto token = frame.token;
                const auto canonical = frame.canonical, raw = frame.raw;
                auto& parent = stack[--depth];
                words[parent.mark + parent.next_child - 1u] = token;
                if (!add(parent.canonical, canonical) || !add(parent.raw, raw)) return result;
                if ((token & branch_bit) != 0u) parent.uniform_children = false;
                else if (parent.first_state == invalid_token) parent.first_state = token;
                else if (parent.first_state != token) parent.uniform_children = false;
            }
        }
    } catch (...) {
        // Includes both existing typed host-quota exceptions and bad_alloc.
        // No partially computed C/U/tokens have been published to result.
        SurfacePaintHostVector<uint32_t>().swap(result.token_words);
        result.root_token = invalid_token;
        result.canonical_mixed_count = 0u;
        result.raw_refinement_branches = 0u;
        result.status = HeightSingleIntervalOracleStatus::Stopped;
        return result;
    }
}
} // namespace Slic3r::GUI
