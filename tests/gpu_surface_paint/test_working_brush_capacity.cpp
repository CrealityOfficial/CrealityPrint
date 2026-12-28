#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorkingRuntime.hpp"

#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace Slic3r::GUI;

static void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

static GpuPaintPersistentHierarchyWorkingSegment make_segment(
    GpuPaintWorkingOperation operation, uint32_t facets)
{
    GpuPaintPersistentHierarchyWorkingSegment segment;
    segment.operation = operation;
    segment.fixed_point.quantum_world = 1.0;
    segment.fixed_point.relation_dimensions = 3u;
    segment.fixed_point.outside_radius_q = 8u;
    segment.fixed_point.precision_edge_limit_q = 1u;
    segment.fixed_point.coordinate_error_q = 2u;
    segment.coverage.coverage_radius_q = 8u;
    segment.roots.resize(facets);
    for (uint32_t facet = 0; facet < facets; ++facet) {
        segment.roots[facet].facet_id = facet;
        segment.roots[facet].bx = 1;
        segment.roots[facet].cy = 1;
    }

    return segment;
}

static void check_retained_wire(GpuPaintWorkingOperation operation, uint32_t limit)
{
    // Revisit the same 1,000 facets, as a long drag does. Historical records
    // grow while distinct frontier demand stays small.
    constexpr uint32_t facets = 1'000u;
    auto segment = make_segment(operation, facets);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState state;
    GpuPaintPersistentHierarchyWorkingReport report;
    for (uint32_t count = 0; count < limit; count += facets) {
        const auto status = gpu_paint_append_persistent_hierarchy_working_wire(
            segment, 1u, facets, wire, state, report);
        if (status != GpuPaintPersistentHierarchyWorkingStatus::Success) {
            std::cerr << "retained_roots=" << wire.roots.size() << " status="
                      << gpu_paint_persistent_hierarchy_working_status_name(status) << '\n';
            throw std::runtime_error("retained wire rejected an append within the operation's root limit");
        }
        if (count == 0u)
            require(wire.roots.capacity() < limit,
                "the first sample must not preallocate the full root ceiling");
    }
    require(wire.roots.size() == limit && wire.initial_frontier_count() == facets,
        "historical roots and distinct frontier must be counted separately");
    uint32_t slice_roots = 0;
    require(gpu_paint_working_new_slice_root_count(
                wire, 0u, static_cast<uint32_t>(wire.segments.size()), slice_roots) &&
            slice_roots == limit,
        "dispatch validation must accept the complete admitted root history");

    const auto old_hash = wire.prefix_payload_hashes.back();
    const auto old_segments = wire.segments.size();
    segment.roots.resize(1u);
    require(gpu_paint_append_persistent_hierarchy_working_wire(
                segment, 1u, facets, wire, state, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::RootLimitExceeded,
        "one record beyond the operation's limit must still be rejected");
    require(wire.roots.size() == limit && wire.segments.size() == old_segments &&
            wire.prefix_payload_hashes.back() == old_hash,
        "over-limit rejection must leave accepted history untouched");
}

static void check_distinct_frontier_capacity()
{
    constexpr uint32_t limit = 12'000'000u;
    constexpr uint32_t source_facets = limit + 1u;
    constexpr uint32_t batch = 100'000u;
    auto segment = make_segment(GpuPaintWorkingOperation::Brush, batch);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState state;
    GpuPaintPersistentHierarchyWorkingReport report;
    for (uint32_t first = 0u; first < limit; first += batch) {
        for (uint32_t facet = 0u; facet < batch; ++facet)
            segment.roots[facet].facet_id = first + facet;
        const auto status = gpu_paint_append_persistent_hierarchy_working_wire(
            segment, 1u, source_facets, wire, state, report);
        if (status != GpuPaintPersistentHierarchyWorkingStatus::Success) {
            std::cerr << "retained_union=" << wire.initial_frontier_count()
                      << " requested_union=" << first + batch << " status="
                      << gpu_paint_persistent_hierarchy_working_status_name(status) << '\n';
            throw std::runtime_error("Brush must append distinct facets across 4M through 12M");
        }
        if (first == 0u)
            require(wire.initial_frontier.capacity() < limit,
                "the first sample must not preallocate the full union ceiling");
        if (first + batch == 4'200'000u) {
            GpuPaintPersistentHierarchyWorkingWire compacted;
            GpuPaintPersistentHierarchyWorkingWireAppendState compacted_state;
            require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(
                        wire, state, 1u, source_facets, compacted, compacted_state, report) ==
                    GpuPaintPersistentHierarchyWorkingStatus::Success &&
                    compacted.initial_frontier_count() == 4'100'000u,
                "compaction must retain a Brush union larger than the GPU queue ceiling");
            require(gpu_paint_admit_persistent_hierarchy_working_wire(
                        compacted, 1'048'576u, UINT64_MAX, report) ==
                    GpuPaintPersistentHierarchyWorkingStatus::Success,
                "a compacted large host union must admit with the ordinary GPU queue");
        }
    }
    require(wire.initial_frontier_count() == limit && wire.roots.size() == limit,
        "all 12M distinct facets must be retained");
    require(gpu_paint_admit_persistent_hierarchy_working_wire(
                wire, 1'048'576u, UINT64_MAX, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success,
        "12M host facets must admit with the unchanged 1M GPU queue");

    segment.roots.resize(1u);
    segment.roots.front().facet_id = 0u;
    require(gpu_paint_append_persistent_hierarchy_working_wire(
                segment, 1u, source_facets, wire, state, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success &&
            wire.initial_frontier_count() == limit && report.appended_frontier_count == 0u,
        "revisiting an existing facet at the limit must not consume another union slot");
    const auto old_hash = wire.prefix_payload_hashes.back();
    const auto old_roots = wire.roots.size();
    const auto old_segments = wire.segments.size();
    segment.roots.front().facet_id = limit;
    require(gpu_paint_append_persistent_hierarchy_working_wire(
                segment, 1u, source_facets, wire, state, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::FrontierLimitExceeded,
        "the 12,000,001st distinct facet must be rejected");
    require(wire.roots.size() == old_roots && wire.segments.size() == old_segments &&
            wire.prefix_payload_hashes.back() == old_hash &&
            wire.initial_frontier_count() == limit &&
            state.frontier_visit_epochs[limit] != state.frontier_epoch,
        "union rejection must preserve accepted history, hash and visitation state");
}

static void check_oversized_union_sample()
{
    const auto segment = make_segment(GpuPaintWorkingOperation::Brush, 12'000'001u);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState state;
    GpuPaintPersistentHierarchyWorkingReport report;
    require(gpu_paint_append_persistent_hierarchy_working_wire(
                segment, 1u, 12'000'001u, wire, state, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::FrontierLimitExceeded &&
            wire.roots.empty() && wire.segments.empty() && !state.initialized,
        "an oversized first sample must reject without unsigned underflow or partial publication");
}

static void check_large_union_bulk_build()
{
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
    segments.emplace_back(make_segment(GpuPaintWorkingOperation::Brush, 4'000'001u));
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingReport report;
    require(gpu_paint_build_persistent_hierarchy_working_wire(segments, 1u, wire, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success &&
            wire.initial_frontier_count() == 4'000'001u,
        "bulk build must use the same larger Brush union limit as append");
}

int main(int argc, char** argv) try
{
    using Operation = GpuPaintWorkingOperation;
    require(gpu_paint_working_root_count_fits(Operation::Brush, 20'000'000u, 1u),
        "Brush must be able to cross the former 20M ceiling");
    for (auto operation : {Operation::Brush, Operation::HeightRange, Operation::RegionCells}) {
        const uint64_t limit = operation == Operation::Brush ? 80'000'000u :
            operation == Operation::HeightRange ? 12'000'000u : 4'000'000u;
        require(gpu_paint_working_root_count_fits(operation, limit - 1u, 1u) &&
                gpu_paint_working_root_count_fits(operation, 0u, limit) &&
                !gpu_paint_working_root_count_fits(operation, limit, 1u) &&
                !gpu_paint_working_root_count_fits(operation, 0u, limit + 1u),
            "operation-specific root limits must be inclusive and remain bounded");
        require(!gpu_paint_working_root_count_fits(operation, UINT64_MAX, 1u) &&
                !gpu_paint_working_root_count_fits(operation, 1u, UINT64_MAX),
            "root admission arithmetic must not wrap");
    }
    require(gpu_paint_working_union_limit(Operation::HeightRange) == 12'000'000u &&
            gpu_paint_working_union_limit(Operation::RegionCells) == 4'000'000u,
        "large height history must not extend fill limits");
    const auto requested = gpu_paint_height_scratch_budget(8'461'756u, 3'295'242u, 160'809u, 2ull << 30);
    require(requested >= 307'758'160u + (64ull << 20) &&
            gpu_paint_height_scratch_budget(64u, 500u, 10u, 2ull << 30) == (256ull << 20) &&
            gpu_paint_height_scratch_budget(64u, 500u, 10u, 128ull << 20) == (128ull << 20) &&
            gpu_paint_height_scratch_budget(8'461'756u, 3'295'242u, 160'809u, 300ull << 20) == (300ull << 20),
        "retained height input needs queue headroom within the device limit");
    require(gpu_paint_persistent_hierarchy_frontier_growth_allowed(
                0u, kGpuPaintPersistentHierarchyWorkingOverflowFrontier, 3'999'999u, false) &&
            !gpu_paint_persistent_hierarchy_frontier_growth_allowed(
                0u, kGpuPaintPersistentHierarchyWorkingOverflowFrontier, 4'000'000u, false),
        "GPU overflow recovery must still stop growing at 4M queue entries");
    // Both the 6 GiB budget and an 80M root payload exceed uint32_t byte counts.
    constexpr uint64_t scratch_budget = 6ull << 30u;
    constexpr uint64_t full_root_bytes = 80'000'000ull * sizeof(GpuPaintSparseFixedPointRootGpuRecord);
    require(full_root_bytes == 5'120'000'000ull && full_root_bytes > UINT32_MAX,
        "the 80M root byte count must not truncate to 32 bits");
    const auto at_budget = gpu_paint_choose_persistent_hierarchy_scratch_growth(
        scratch_budget, scratch_budget, scratch_budget,
        scratch_budget, scratch_budget, 8ull << 30u);
    require(at_budget.policy != GpuPaintPersistentHierarchyScratchGrowthPolicy::Rejected &&
            at_budget.selected_scratch_bytes == scratch_budget,
        "the exact 6 GiB scratch boundary must remain representable");
    const auto over_budget = gpu_paint_choose_persistent_hierarchy_scratch_growth(
        scratch_budget + 1u, scratch_budget + 1u, scratch_budget,
        scratch_budget + 1u, scratch_budget + 1u, 8ull << 30u);
    require(over_budget.policy == GpuPaintPersistentHierarchyScratchGrowthPolicy::Rejected,
        "scratch demand one byte above 6 GiB must still be rejected");
    std::cout << "PASS: operation-specific root boundaries, 6 GiB scratch and overflow protection\n";
    if (argc > 1 && std::string_view(argv[1]) == "--large") {
        check_retained_wire(GpuPaintWorkingOperation::Brush, 80'000'000u);
        check_retained_wire(GpuPaintWorkingOperation::HeightRange, 12'000'000u);
        std::cout << "PASS: CPU wire append and slice counts (80M Brush / 12M Height), atomic rejection\n";
    }
    if (argc > 1 && (std::string_view(argv[1]) == "--frontier" ||
                    std::string_view(argv[1]) == "--large")) {
        check_distinct_frontier_capacity();
        check_large_union_bulk_build();
        check_oversized_union_sample();
        std::cout << "PASS: 12M distinct Brush facets, 1M GPU queue admission, compact/build, atomic rejection\n";
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
