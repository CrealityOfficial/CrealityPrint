#include "RegressionMetrics.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageCache.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/BrushFacetBatchPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/WorkingCacheGrowthPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorkingRuntime.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/StrokeQueue.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"

#include <filesystem>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

using namespace Slic3r;
using namespace Slic3r::GUI;
using GpuPaintTest::CaseMetrics;

namespace {
constexpr uint64_t mib = 1ull << 20u;
constexpr uint64_t frontier_bytes = 2u * sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
constexpr uint64_t legacy_frontier_bytes = 2u * 64u;
static_assert(frontier_bytes == 192u, "current scratch model is two explicit 96-byte frontier queues");

void require(bool okay, const char* why)
{
    if (!okay) throw std::runtime_error(why);
}

void sample(CaseMetrics& metrics, const char* phase)
{
    metrics.sample_host(phase, surface_paint_host_memory().stats().used_bytes);
}

void check_fits(uint32_t selected, uint32_t current, uint32_t roots,
    uint64_t scratch, uint64_t scratch_budget, uint64_t residency, uint64_t residency_budget)
{
    require(selected >= roots && selected < current, "smaller slice must retain every initial root");
    const auto retired = uint64_t(current - selected) * frontier_bytes;
    require(scratch >= retired && scratch - retired <= scratch_budget,
        "selected frontier cannot cross the unchanged scratch budget");
    require(residency >= retired && residency - retired <= residency_budget,
        "selected frontier cannot cross the independent residency budget");
}

void materialized_empty_prefix(CaseMetrics& metrics)
{
    // Log stroke 9: local root/page cursor 0, local capacity 1, one applied
    // overlap segment, immutable parent cursor/capacity 651264/651264 plus
    // the empty child's one-slot reserve. Combined capacity is 651265. The
    // generic checkpoint planner sees parent capacity progress every time,
    // even with a deliberately stricter no-progress latch than the logged false.
    const auto legacy = gpu_paint_plan_persistent_hierarchy_checkpoint_after_budget_pressure(
        GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget, true,
        true, 1u, 137u, 0u, 651264u, 651265u, 1u, true);
    require(legacy.request_checkpoint, "logged physical parent shape must reproduce apparent checkpoint progress");
    require(!gpu_paint_budget_pressure_checkpoint_has_progress(true, 1u, GpuPaintWorkingOperation::Brush) &&
        !gpu_paint_budget_pressure_checkpoint_has_progress(true, 0u, GpuPaintWorkingOperation::Brush),
        "already archived overlap cannot justify repeated empty checkpoints");
    sample(metrics, "materialized_prefix_has_no_retirable_wire");
}

void useful_checkpoint_guards(CaseMetrics& metrics)
{
    require(gpu_paint_budget_pressure_checkpoint_has_progress(false, 1u, GpuPaintWorkingOperation::Brush),
        "unmaterialized READY must still be checkpointable");
    for (const uint32_t applied : {2u, 63u, 64u, 65u, 102u})
        require(gpu_paint_budget_pressure_checkpoint_has_progress(true, applied, GpuPaintWorkingOperation::HeightRange) &&
            gpu_paint_checkpoint_requires_wire_compaction(applied),
            "archived prefix with retirable wire must retain checkpoint recovery");
    sample(metrics, "useful_archive_and_wire_compaction_retained");
}

void history_retirement_requires_a_coverage_seal(CaseMetrics& metrics)
{
    require(!gpu_paint_working_history_may_retire(GpuPaintWorkingOperation::Brush),
        "Brush boundary children still need the complete accepted geometry history");
    require(gpu_paint_working_history_may_retire(GpuPaintWorkingOperation::HeightRange) &&
        gpu_paint_working_history_may_retire(GpuPaintWorkingOperation::RegionCells),
        "HeightRange and RegionCells retain their explicit history-retirement contracts");
    require(!gpu_paint_working_history_may_retire(static_cast<GpuPaintWorkingOperation>(255u)),
        "an unknown operation cannot claim a coverage seal");
    sample(metrics, "typed_history_retirement_contract");
}

void materialized_brush_history_is_not_retirable(CaseMetrics& metrics)
{
    for (const uint32_t applied : {0u, 1u, 2u, 63u, 64u, 65u, 102u, 500u})
        require(!gpu_paint_budget_pressure_checkpoint_has_progress(true, applied,
            GpuPaintWorkingOperation::Brush),
            "even a long archived Brush prefix cannot justify checkpointing by retiring needed geometry");
    require(gpu_paint_budget_pressure_checkpoint_has_progress(false, 500u, GpuPaintWorkingOperation::Brush),
        "a fresh local Brush delta may still benefit from exact archive publication");
    for (const auto operation : {GpuPaintWorkingOperation::HeightRange, GpuPaintWorkingOperation::RegionCells})
        require(gpu_paint_budget_pressure_checkpoint_has_progress(true, 2u, operation),
            "a contractually retirable archived prefix still permits checkpoint recovery");
    sample(metrics, "archived_brush_keeps_complete_geometry");
}

void logged_frontier_budget(CaseMetrics& metrics)
{
    constexpr uint32_t current = 2'560'000u;
    constexpr uint64_t legacy_scratch = 329'336'240u;
    constexpr uint64_t fixed_scratch = legacy_scratch - uint64_t(current) * legacy_frontier_bytes;
    constexpr uint64_t scratch = uint64_t(current) * frontier_bytes + fixed_scratch;
    static_assert(fixed_scratch == 1'656'240u && scratch == 493'176'240u);
    constexpr uint64_t residency = scratch + 144u * mib;
    const auto selected = gpu_paint_reduced_slice_frontier_capacity(32u, 16u,
        current, 65'536u, 720u, scratch, 256u * mib, residency, 512u * mib);
    check_fits(selected, current, 720u, scratch, 256u * mib, residency, 512u * mib);
    require(selected <= 65'536u, "new slice should start from the bounded preferred frontier");
    std::cout << "ConeScratchAbi legacy_frontier_record_bytes=64 current_frontier_record_bytes="
        << sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord)
        << " legacy_exact_scratch_bytes=" << legacy_scratch << " fixed_scratch_bytes=" << fixed_scratch
        << " current_exact_scratch_bytes=" << scratch << " scratch_budget_bytes=" << 256u * mib << '\n';
    sample(metrics, "legacy_fixed_cost_replanned_with_current_frontier_abi");
}

void residency_is_independent(CaseMetrics& metrics)
{
    constexpr uint32_t current = 8192u;
    constexpr uint64_t scratch = current * frontier_bytes + 1024u;
    constexpr uint64_t residency = scratch + 2u * mib;
    constexpr uint64_t residency_budget = 2u * mib + 256u * 1024u;
    const auto selected = gpu_paint_reduced_slice_frontier_capacity(2u, 1u,
        current, 4096u, 16u, scratch, 4u * mib, residency, residency_budget);
    check_fits(selected, current, 16u, scratch, 4u * mib, residency, residency_budget);
    require(selected < 4096u, "residency may constrain a frontier that fits scratch alone");
    sample(metrics, "residency_intersection_applied");
}

void initial_roots_are_a_floor(CaseMetrics& metrics)
{
    constexpr uint64_t bytes = 8192u * frontier_bytes + 1024u;
    const auto selected = gpu_paint_reduced_slice_frontier_capacity(2u, 1u,
        8192u, 1024u, 2048u, bytes, 512u * 1024u, bytes, 512u * 1024u);
    check_fits(selected, 8192u, 2048u, bytes, 512u * 1024u, bytes, 512u * 1024u);
    sample(metrics, "initial_root_floor_preserved");
}

void same_slice_keeps_observed_demand(CaseMetrics& metrics)
{
    constexpr uint64_t bytes = 8192u * frontier_bytes + 1024u;
    for (const auto slices : {std::pair{2u, 2u}, std::pair{1u, 1u}, std::pair{2u, 3u}})
        require(gpu_paint_reduced_slice_frontier_capacity(slices.first, slices.second,
            8192u, 1024u, 1u, bytes, 256u * 1024u, bytes, 256u * 1024u) == 0u,
            "same or larger slice must keep its overflow-observed frontier preference");
    sample(metrics, "same_slice_growth_is_not_undone");
}

void invalid_shapes_keep_current_preference(CaseMetrics& metrics)
{
    constexpr uint64_t bytes = 8192u * frontier_bytes + 1024u;
    for (const auto slices : {std::pair{0u, 0u}, std::pair{2u, 0u}, std::pair{0u, 1u}})
        require(gpu_paint_reduced_slice_frontier_capacity(slices.first, slices.second,
            8192u, 1024u, 1u, bytes, mib, bytes, mib) == 0u,
            "invalid slices cannot install a smaller frontier");
    require(gpu_paint_reduced_slice_frontier_capacity(2u, 1u, 0u, 1024u, 1u,
        1024u, mib, 1024u, mib) == 0u,
        "zero current capacity cannot grant recovery");
    sample(metrics, "invalid_capacity_shapes_rejected");
}

void true_shortfall_stays_rejected(CaseMetrics& metrics)
{
    constexpr uint64_t queues = 8192u * frontier_bytes;
    require(gpu_paint_reduced_slice_frontier_capacity(2u, 1u, 8192u, 1024u, 1u,
        queues + mib, mib, queues + mib, 4u * mib) == 0u,
        "frontier cannot hide fixed scratch already consuming the complete budget");
    require(gpu_paint_reduced_slice_frontier_capacity(2u, 1u, 8192u, 1024u, 1u,
        queues + 1024u, 4u * mib, queues + mib, mib) == 0u,
        "frontier cannot hide fixed residency consuming the complete budget");
    require(gpu_paint_reduced_slice_frontier_capacity(2u, 1u, 8192u, 1024u, 2048u,
        queues + 1024u, 128u * 1024u, queues + 1024u, 128u * 1024u) == 0u,
        "budget cannot fit fewer frontier records than initial roots");
    sample(metrics, "true_budget_shortfall_remains_finite");
}

void address_arithmetic_is_checked(CaseMetrics& metrics)
{
    constexpr uint32_t current = std::numeric_limits<uint32_t>::max();
    constexpr uint64_t queues = uint64_t(current) * frontier_bytes;
    const auto selected = gpu_paint_reduced_slice_frontier_capacity(2u, 1u,
        current, 1024u, 2u, queues + 1024u, 4096u, queues + 1536u, 4096u);
    check_fits(selected, current, 2u, queues + 1024u, 4096u, queues + 1536u, 4096u);
    require(gpu_paint_reduced_slice_frontier_capacity(2u, 1u, 8192u, 1024u, 1u,
        127u, mib, 127u, mib) == 0u,
        "inconsistent exact bytes cannot underflow into artificial headroom");
    require(gpu_paint_reduced_slice_frontier_capacity(2u, 1u, current, 1024u, 1u,
        UINT64_MAX, mib, UINT64_MAX, mib) == 0u,
        "huge fixed owner bytes cannot wrap into an admitted frontier");
    sample(metrics, "64_bit_byte_and_32_bit_capacity_boundaries");
}

void queue_input_is_retained_and_released(CaseMetrics& metrics)
{
    const auto host_before = surface_paint_host_memory().stats().used_bytes;
    GpuPaintStrokeQueue queue;
    GpuPaintQueuedStroke stroke;
    stroke.object_id = 10u; stroke.volume_id = 11u; stroke.mesh_idx = 0;
    stroke.mesh_revision = 1u; stroke.target = 2u;
    GpuPaintStrokeBrushSample point;
    point.cursor_type = TriangleSelector::CIRCLE; point.state_value = 2u;
    point.radius = 4.66f; point.dir = Vec3f::UnitZ();
    require(queue.begin(stroke, point), "real queue must accept frozen input");
    for (unsigned i = 1u; i < 65u; ++i) {
        point.p0 = Vec3f(float(i) / 8.f, 0.f, 10.f);
        require(queue.append(point), "real queue must retain horizontal samples");
    }
    queue.seal();
    auto input = queue.pending.front();
    const std::weak_ptr<GpuPaintQueuedStroke> owner = input;
    const auto count = input->samples.size();
    const auto tail = input->samples.back().p0;
    const auto revision = queue.revision;
    const auto bytes = queue.bytes();
    metrics.sample("sealed_queue_before_replanning", bytes, queue.authority_pending_count());
    for (unsigned retry = 0u; retry < 32u; ++retry) {
        const auto selected = gpu_paint_reduced_slice_frontier_capacity(2u, 1u,
            8192u, 1024u, 16u, 8192u * frontier_bytes + 1024u, 256u * 1024u,
            8192u * frontier_bytes + 1024u, mib);
        require(selected != 0u && queue.revision == revision && queue.bytes() == bytes &&
            queue.pending.front() == input && input->samples.size() == count &&
            input->samples.back().p0 == tail && !input->authority_committed && !queue.failed,
            "scheduling recovery cannot consume or modify accepted paint input");
    }
    queue.clear();
    input.reset();
    require(owner.expired(), "cancelled queue must release its frozen input owner");
    require(queue.bytes() == 0u && queue.pending.empty() && queue.undone.empty(),
        "queue cancellation must retire its ledger without growing a retry backlog");
    metrics.sample("queue_owner_released", queue.bytes(), queue.authority_pending_count());
    require(surface_paint_host_memory().stats().used_bytes == host_before,
        "pure budget recovery must not manufacture paint-host allocations");
    sample(metrics, "paint_host_ledger_unchanged");
}

GpuPaintPersistentHierarchyWorkingWire facet_wire(
    std::initializer_list<std::initializer_list<uint32_t>> descriptors)
{
    GpuPaintPersistentHierarchyWorkingWire wire;
    for (const auto facets : descriptors) {
        GpuPaintPersistentHierarchyWorkingSegmentGpuRecord segment{};
        segment.operation = uint32_t(GpuPaintWorkingOperation::Brush);
        segment.root_offset = uint32_t(wire.roots.size());
        segment.root_count = uint32_t(facets.size());
        wire.segments.push_back(segment);
        for (const auto facet : facets) {
            GpuPaintSparseFixedPointRootGpuRecord root{};
            root.facet_id = facet;
            wire.roots.push_back(root);
        }
    }
    return wire;
}

void facet_batch_keeps_longest_original_prefix(CaseMetrics& metrics)
{
    // Sorting facet 2 reveals descriptor 3 first, but facet 9 conflicts at
    // descriptor 2. The cut must use the earliest original descriptor index.
    const auto wire = facet_wire({{9u}, {2u}, {9u}, {2u}, {7u}});
    const auto before = wire.segments;
    const auto plan = gpu_paint_plan_brush_facet_batch(wire, 0u, 5u, 10u);
    require(plan.valid && plan.target_segment_count == 2u && plan.conflicting_facet == 9u,
        "facet batches must keep the longest original prefix before the first repeated source facet");
    require(plan.inspected_root_count == 5u && plan.workspace_payload_bytes >= 5u * 8u,
        "the complete proposed range must be validated with bounded reported workspace");
    for (size_t i = 0u; i < before.size(); ++i)
        require(wire.segments[i].root_offset == before[i].root_offset &&
            wire.segments[i].root_count == before[i].root_count,
            "parallel planning cannot reorder or rewrite accepted descriptors");
    sample(metrics, "earliest_descriptor_conflict_preserves_original_prefix");
}

void independent_facets_keep_parallel_multi_root_batches(CaseMetrics& metrics)
{
    const auto wire = facet_wire({{5u, 2u}, {7u}, {0u, 9u, 3u}});
    const auto plan = gpu_paint_plan_brush_facet_batch(wire, 0u, 3u, 10u);
    require(plan.valid && plan.target_segment_count == 3u &&
        plan.conflicting_facet == UINT32_MAX && plan.inspected_root_count == 6u,
        "disjoint multi-root descriptors must remain in one parallel batch");
    sample(metrics, "disjoint_multi_root_descriptors_remain_parallel");
}

void facet_batch_only_conflicts_with_new_descriptors(CaseMetrics& metrics)
{
    const auto wire = facet_wire({{4u, 6u}, {4u}, {6u}, {4u}});
    const auto plan = gpu_paint_plan_brush_facet_batch(wire, 1u, 4u, 8u);
    require(plan.valid && plan.target_segment_count == 3u &&
        plan.conflicting_facet == 4u && plan.inspected_root_count == 3u,
        "an already applied facet must not block its next ordered operation");
    const auto resumed = gpu_paint_plan_brush_facet_batch(wire, 3u, 4u, 8u);
    require(resumed.valid && resumed.target_segment_count == 4u,
        "a conflicting descriptor must remain accepted and run in the next batch");
    sample(metrics, "applied_prefix_does_not_prevent_new_facet_progress");
}

void duplicate_roots_in_one_descriptor_are_invalid(CaseMetrics& metrics)
{
    const auto wire = facet_wire({{1u, 1u}, {2u}});
    const auto used = surface_paint_host_memory().stats().used_bytes;
    require(!gpu_paint_plan_brush_facet_batch(wire, 0u, 2u, 4u).valid,
        "duplicate roots within one descriptor violate the input contract");
    require(surface_paint_host_memory().stats().used_bytes == used,
        "invalid descriptor roots must release temporary workspace");
    sample(metrics, "invalid_repeated_root_releases_workspace");
}

void empty_and_invalid_batch_ranges_are_rejected(CaseMetrics& metrics)
{
    const auto wire = facet_wire({{0u}, {1u}});
    for (const auto range : {std::pair{0u, 0u}, std::pair{1u, 1u},
            std::pair{2u, 1u}, std::pair{0u, 3u}, std::pair{UINT32_MAX, UINT32_MAX}})
        require(!gpu_paint_plan_brush_facet_batch(wire, range.first, range.second, 2u).valid,
            "empty, reversed or out-of-wire ranges cannot produce a GPU batch");
    require(!gpu_paint_plan_brush_facet_batch({}, 0u, 1u, 2u).valid &&
        !gpu_paint_plan_brush_facet_batch(wire, 0u, 1u, 0u).valid,
        "missing source roots or descriptors cannot claim a valid batch");
    sample(metrics, "invalid_batch_ranges_admit_no_work");
}

void facet_batch_root_spans_are_checked(CaseMetrics& metrics)
{
    const auto original = facet_wire({{0u}, {1u}});
    for (const auto shape : {std::pair{0u, 0u}, std::pair{2u, 1u},
            std::pair{UINT32_MAX, 1u}, std::pair{1u, UINT32_MAX},
            std::pair{0u, kGpuPaintPersistentHierarchyWorkingMaxBrushRoots + 1u}}) {
        auto wire = original;
        wire.segments[0].root_offset = shape.first;
        wire.segments[0].root_count = shape.second;
        require(!gpu_paint_plan_brush_facet_batch(wire, 0u, 2u, 2u).valid,
            "zero, overflowing, missing or over-quota root spans must fail before indexing");
    }
    sample(metrics, "root_span_and_count_arithmetic_checked");
}

void facet_batch_ids_and_operations_fail_closed(CaseMetrics& metrics)
{
    const auto original = facet_wire({{0u}, {0u}, {1u}});
    for (const auto facet : {2u, UINT32_MAX}) {
        auto wire = original;
        wire.roots.back().facet_id = facet;
        require(!gpu_paint_plan_brush_facet_batch(wire, 0u, 3u, 2u).valid,
            "invalid facet IDs must fail even after an earlier prefix conflict");
    }
    for (const auto operation : {uint32_t(GpuPaintWorkingOperation::HeightRange),
            uint32_t(GpuPaintWorkingOperation::RegionCells), UINT32_MAX}) {
        auto wire = original;
        wire.segments[1].operation = operation;
        require(!gpu_paint_plan_brush_facet_batch(wire, 0u, 3u, 2u).valid,
            "mixed operations cannot claim Brush ordering safety");
    }
    auto unknown = original;
    unknown.segments.front().operation = UINT32_MAX;
    require(!gpu_paint_plan_brush_facet_batch(unknown, 0u, 3u, 2u).valid,
        "an unknown operation must not inherit another operation's batching contract");
    sample(metrics, "invalid_facet_and_operation_are_rejected");
}

void non_brush_batching_remains_unchanged(CaseMetrics& metrics)
{
    for (const auto operation : {GpuPaintWorkingOperation::HeightRange, GpuPaintWorkingOperation::RegionCells}) {
        auto wire = facet_wire({{0u}, {0u}, {0u}});
        for (auto& segment : wire.segments) segment.operation = uint32_t(operation);
        SurfacePaintHostMemoryScope no_workspace(0u);
        const auto plan = gpu_paint_plan_brush_facet_batch(wire, 1u, 3u, 1u);
        require(plan.valid && plan.target_segment_count == 3u &&
            plan.inspected_root_count == 0u && plan.workspace_payload_bytes == 0u &&
            no_workspace.peak_bytes == 0u && no_workspace.used_bytes == 0u,
            "HeightRange and RegionCells must retain their original quantum without Brush workspace");
    }
    sample(metrics, "height_and_region_keep_original_parallel_batches");
}

void facet_workspace_is_accounted_and_released(CaseMetrics& metrics)
{
    const auto wire = facet_wire({{0u, 1u}, {2u, 3u}, {0u}});
    const auto before = surface_paint_host_memory().stats();
    uint64_t peak = 0u;
    {
        SurfacePaintHostMemoryScope scope(1024u);
        const auto plan = gpu_paint_plan_brush_facet_batch(wire, 0u, 3u, 4u);
        require(plan.valid && scope.valid && scope.used_bytes == 0u &&
            scope.peak_bytes >= plan.workspace_payload_bytes && scope.peak_bytes != 0u,
            "facet workspace must be charged including allocator overhead and released before returning");
        peak = scope.peak_bytes;
    }
    // This peak comes from the private producer quota, including allocator
    // overhead; CPU process counters remain boundary samples in the report.
    metrics.sample_host("facet_workspace_measured_private_peak", before.used_bytes + peak);
    {
        SurfacePaintHostMemoryScope no_workspace(0u);
        bool rejected = false;
        try { (void)gpu_paint_plan_brush_facet_batch(wire, 0u, 3u, 4u); }
        catch (const SurfacePaintHostMemoryScopeExceeded&) { rejected = true; }
        require(rejected && no_workspace.valid && no_workspace.used_bytes == 0u &&
            no_workspace.peak_bytes == 0u && no_workspace.rejected_bytes != 0u,
            "zero private workspace quota must fail without acquiring or leaking memory");
    }
    require(surface_paint_host_memory().stats().used_bytes == before.used_bytes,
        "leaving a rejected private scope must restore the host ledger");
    struct RestoreLimit {
        uint64_t previous;
        ~RestoreLimit() { surface_paint_host_memory().set_limit(previous); }
    } restore{before.limit_bytes};
    surface_paint_host_memory().set_limit(before.used_bytes);
    bool rejected = false;
    try { (void)gpu_paint_plan_brush_facet_batch(wire, 0u, 3u, 4u); }
    catch (const SurfacePaintHostMemoryExceeded&) { rejected = true; }
    const auto after = surface_paint_host_memory().stats();
    require(rejected && after.used_bytes == before.used_bytes && after.by_kind == before.by_kind,
        "zero host headroom must reject before mutation and leave no temporary allocation");
    sample(metrics, "facet_workspace_rejected_without_leaking_ledger");
}


GpuPaintPersistentHierarchyWorkingWire repeated_facet_wire(uint32_t descriptors)
{
    GpuPaintPersistentHierarchyWorkingWire wire;
    wire.segments.resize(descriptors);
    wire.roots.resize(descriptors);
    for (uint32_t i = 0u; i < descriptors; ++i) {
        wire.segments[i].operation = uint32_t(GpuPaintWorkingOperation::Brush);
        wire.segments[i].root_offset = i;
        wire.segments[i].root_count = 1u;
        wire.roots[i].facet_id = 0u;
    }
    return wire;
}

void ordered_packet_keeps_absolute_range_and_bit31(CaseMetrics& metrics)
{
    const auto wire = repeated_facet_wire(112u);
    const auto ordered = gpu_paint_plan_brush_facet_batch(wire, 70u, 112u, 1u,
        GpuPaintBrushBatchSemantics::OrderedPredicates32);
    const auto independent = gpu_paint_plan_brush_facet_batch(wire, 70u, 112u, 1u);
    require(ordered.valid && ordered.ordered_predicates && ordered.target_segment_count == 102u &&
        ordered.inspected_root_count >= 32u && ordered.inspected_root_count <= 42u,
        "ordered packet must preserve the absolute 70-to-102 prefix including bit 31 on one repeated facet");
    require(independent.valid && !independent.ordered_predicates && independent.target_segment_count == 71u,
        "default independent-facet semantics must retain the sequential oracle policy");
    sample(metrics, "ordered_32_predicates_keep_absolute_indices_and_default_oracle");
}

void explicit_wide_packet_keeps_absolute_range_and_legacy_modes(CaseMetrics& metrics)
{
    const auto wire = repeated_facet_wire(144u);
    // Value4 is the specified new Adaptive64 mode. The old public policy
    // rejects it, giving a real behavioral RED without a compile-only failure.
    const auto wide = gpu_paint_plan_brush_facet_batch(wire, 70u, 144u, 1u,
        static_cast<GpuPaintBrushBatchSemantics>(4u));
    require(wide.valid && wide.ordered_predicates && wide.target_segment_count == 134u,
        "explicit ordered64 must keep absolute descriptors70-through133 including bit63");
    const auto legacy = gpu_paint_plan_brush_facet_batch(wire, 70u, 144u, 1u,
        GpuPaintBrushBatchSemantics::Adaptive);
    const auto ordered32 = gpu_paint_plan_brush_facet_batch(wire, 70u, 144u, 1u,
        GpuPaintBrushBatchSemantics::OrderedPredicates32);
    const auto independent = gpu_paint_plan_brush_facet_batch(wire, 70u, 144u, 1u);
    require(legacy.valid && legacy.target_segment_count == 102u &&
        ordered32.valid && ordered32.target_segment_count == 102u &&
        independent.valid && independent.target_segment_count == 71u,
        "explicit64 cannot change legacy Adaptive32, Ordered32 or independent policy");
    const auto used = surface_paint_host_memory().stats().used_bytes;
    for (const auto mode : {GpuPaintBrushBatchSemantics::OrderedPredicates64,
            GpuPaintBrushBatchSemantics::Adaptive64}) {
        // Literal accepted prefixes cover both mask halves and a short final
        // packet; the source always retains its nonzero absolute base70.
        for (const auto boundary : {std::pair<uint32_t, uint32_t>{71u, 71u},
                {101u, 101u}, {102u, 102u}, {103u, 103u}, {133u, 133u},
                {134u, 134u}, {135u, 134u}, {144u, 134u}}) {
            const auto plan = gpu_paint_plan_brush_facet_batch(wire, 70u, boundary.first, 1u, mode);
            require(plan.valid && plan.target_segment_count == boundary.second &&
                plan.ordered_predicates == (boundary.second != 71u),
                "explicit64 must preserve literal1/31/32/33/63/64/65/74 suffix boundaries");
        }
        require(!gpu_paint_plan_brush_facet_batch(facet_wire({{0u, 0u}, {0u}}),
            0u, 2u, 1u, mode).valid,
            "explicit64 cannot authorize a duplicate facet inside one descriptor");
        {
            SurfacePaintHostMemoryScope no_workspace(0u);
            bool rejected = false;
            try { (void)gpu_paint_plan_brush_facet_batch(wire, 70u, 134u, 1u, mode); }
            catch (const SurfacePaintHostMemoryScopeExceeded&) { rejected = true; }
            require(rejected && no_workspace.valid && no_workspace.used_bytes == 0u,
                "explicit64 keeps the existing private host workspace quota");
        }
    }
    auto irregular = wire;
    irregular.segments[71u].root_offset = 70u;
    require(!gpu_paint_plan_brush_facet_batch(irregular, 70u, 134u, 1u,
            GpuPaintBrushBatchSemantics::OrderedPredicates64).valid,
        "explicit ordered64 cannot authorize a noncontiguous append arena");
    const auto independent_fallback = gpu_paint_plan_brush_facet_batch(irregular, 70u, 134u, 1u,
        GpuPaintBrushBatchSemantics::Adaptive64);
    require(independent_fallback.valid && !independent_fallback.ordered_predicates &&
        independent_fallback.target_segment_count == 71u,
        "adaptive64 retains a safe independent prefix when ordered ownership is unqualified");
    require(!gpu_paint_plan_brush_facet_batch(wire, 70u, 134u, 1u,
        static_cast<GpuPaintBrushBatchSemantics>(5u)).valid,
        "unknown semantics5 cannot authorize a wide packet");
    require(surface_paint_host_memory().stats().used_bytes == used,
        "explicit64 boundary and rejection controls release their workspace");
    sample(metrics, "explicit64_absolute_bit63_and_legacy_modes_preserved");
}


void ordered_packet_invalid_inputs_fail_closed(CaseMetrics& metrics)
{
    const auto used = surface_paint_host_memory().stats().used_bytes;
    const auto duplicate = facet_wire({{1u, 1u}, {0u}});
    require(!gpu_paint_plan_brush_facet_batch(duplicate, 0u, 2u, 2u,
        GpuPaintBrushBatchSemantics::OrderedPredicates32).valid,
        "ordered fusion cannot permit duplicate roots inside one descriptor");
    for (unsigned mutation = 0u; mutation < 4u; ++mutation) {
        auto wire = facet_wire({{0u}, {1u}, {0u}});
        if (mutation == 0u) wire.roots.back().facet_id = UINT32_MAX;
        if (mutation == 1u) wire.segments[1].operation = uint32_t(GpuPaintWorkingOperation::HeightRange);
        if (mutation == 2u) wire.segments[1].root_count = UINT32_MAX;
        if (mutation == 3u) wire.segments.front().operation = UINT32_MAX;
        require(!gpu_paint_plan_brush_facet_batch(wire, 0u, 3u, 2u,
            GpuPaintBrushBatchSemantics::OrderedPredicates32).valid,
            "ordered predicates require valid source IDs, operation and checked root spans");
    }
    require(!gpu_paint_plan_brush_facet_batch(repeated_facet_wire(2u), 0u, 2u, 1u,
        static_cast<GpuPaintBrushBatchSemantics>(255u)).valid,
        "unknown batch semantics cannot authorize same-facet fusion");
    require(surface_paint_host_memory().stats().used_bytes == used,
        "invalid ordered packets must release temporary host allocations");
    sample(metrics, "ordered_packet_rejection_releases_workspace");
}

void ordered_tail_and_other_operations_keep_their_contract(CaseMetrics& metrics)
{
    const auto tail = gpu_paint_plan_brush_facet_batch(repeated_facet_wire(112u), 111u, 112u, 1u,
        GpuPaintBrushBatchSemantics::OrderedPredicates32);
    require(tail.valid && tail.target_segment_count == 112u,
        "the final partial packet must retain its single accepted descriptor");
    for (const auto operation : {GpuPaintWorkingOperation::HeightRange, GpuPaintWorkingOperation::RegionCells}) {
        auto wire = facet_wire({{0u}, {0u}, {0u}});
        for (auto& segment : wire.segments) segment.operation = uint32_t(operation);
        SurfacePaintHostMemoryScope no_workspace(0u);
        const auto plan = gpu_paint_plan_brush_facet_batch(wire, 0u, 3u, 1u,
            GpuPaintBrushBatchSemantics::OrderedPredicates32);
        require(plan.valid && !plan.ordered_predicates && plan.target_segment_count == 3u &&
            plan.workspace_payload_bytes == 0u && no_workspace.peak_bytes == 0u,
            "Height and Region cannot inherit Brush ordered classification or workspace");
    }
    const auto wire = repeated_facet_wire(32u);
    const auto used = surface_paint_host_memory().stats().used_bytes;
    {
        SurfacePaintHostMemoryScope no_workspace(0u);
        bool rejected = false;
        try { (void)gpu_paint_plan_brush_facet_batch(wire, 0u, 32u, 1u,
            GpuPaintBrushBatchSemantics::OrderedPredicates32); }
        catch (const SurfacePaintHostMemoryScopeExceeded&) { rejected = true; }
        require(rejected && no_workspace.valid && no_workspace.used_bytes == 0u,
            "ordered packet workspace must respect the existing private host quota");
    }
    require(surface_paint_host_memory().stats().used_bytes == used,
        "ordered quota rejection must release its allocation ledger");
    sample(metrics, "partial_packet_and_non_brush_semantics_remain_bounded");
}

GpuPaintWorkingCacheGrowthRequest cache_growth_request()
{
    GpuPaintWorkingCacheGrowthRequest r;
    r.archive_blocks = 600u; r.packet_blocks = 288u; r.draw_reserve_blocks = 16u;
    r.metadata_bytes = 65536u;
    r.checkpoint_existing_bytes = 64u * mib;
    r.checkpoint_destination_fixed_bytes = 4u * mib;
    r.next_dispatch_fixed_bytes = 128u * mib;
    r.configured_budget_bytes = r.device_budget_bytes = 512u * mib;
    r.device_buffer_limit_bytes = 256u * mib;
    r.growth_qualified = r.device_telemetry_valid = true;
    return r;
}

uint64_t cache_payload(const GpuPaintWorkingCacheGrowthRequest& r, uint32_t blocks)
{
    return r.metadata_bytes + uint64_t(blocks) * r.block_payload_bytes;
}

void cache_growth_prefers_full_archive_when_both_phases_fit(CaseMetrics& metrics)
{
    const auto r = cache_growth_request();
    const auto p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && p.expanded && p.selected_blocks == r.archive_blocks &&
        p.cache_bytes == cache_payload(r, r.archive_blocks) &&
        p.checkpoint_peak_bytes == r.checkpoint_existing_bytes + r.checkpoint_destination_fixed_bytes + p.cache_bytes &&
        p.next_dispatch_peak_valid && p.next_dispatch_peak_bytes == r.next_dispatch_fixed_bytes + p.cache_bytes &&
        p.checkpoint_peak_bytes <= r.configured_budget_bytes && p.next_dispatch_peak_bytes <= r.configured_budget_bytes,
        "full residency must charge old/new overlap and the next dispatch independently");
    std::cout << "CacheGrowthFull selected_blocks=" << p.selected_blocks << " cache_bytes=" << p.cache_bytes
        << " checkpoint_peak_bytes=" << p.checkpoint_peak_bytes << " next_dispatch_peak_bytes=" << p.next_dispatch_peak_bytes << '\n';
    sample(metrics, "full_archive_fits_old_new_and_next_dispatch_peaks");
}

void cache_growth_large_root_requires_a_usable_cache(CaseMetrics& metrics)
{
    auto r = cache_growth_request();
    r.archive_blocks = 1000u; r.packet_blocks = 1u; r.draw_reserve_blocks = 98u;
    r.device_buffer_limit_bytes = cache_payload(r, 196u);
    auto p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && p.expanded && p.selected_blocks == 196u,
        "a 98-block root needs 196 partial slots even when the next packet is small");
    r.packet_blocks = 0u;
    p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && p.selected_blocks == 196u,
        "a final checkpoint without lookahead still needs a usable root cache");
    for (unsigned missing = 0u; missing < 8u; ++missing) {
        auto insufficient = r;
        if (missing == 0u) insufficient.growth_qualified = false;
        if (missing == 1u) insufficient.device_telemetry_valid = false;
        if (missing == 2u) insufficient.device_budget_bytes = 0u;
        if (missing == 3u) insufficient.device_buffer_limit_bytes = 0u;
        if (missing == 4u) insufficient.next_dispatch_fixed_bytes = 0u;
        if (missing == 5u) --insufficient.device_buffer_limit_bytes;
        if (missing == 6u) insufficient.configured_budget_bytes =
            insufficient.checkpoint_existing_bytes + insufficient.checkpoint_destination_fixed_bytes + cache_payload(r, 196u) - 1u;
        if (missing == 7u) insufficient.device_budget_bytes =
            insufficient.next_dispatch_fixed_bytes + cache_payload(r, 196u) - 1u;
        require(!gpu_paint_plan_working_cache_growth(insufficient).valid,
            "missing proof or one missing byte must not fall back to an unusable 192-slot cache");
    }
    r.archive_blocks = 195u;
    p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && p.selected_blocks == 195u,
        "full residency needs no extra draw reserve, unlike a partial cache");
    sample(metrics, "large_root_98_requires_budgeted_196_partial_or_full_residency");
}

void cache_growth_unknown_telemetry_keeps_default(CaseMetrics& metrics)
{
    for (unsigned missing = 0u; missing < 5u; ++missing) {
        auto r = cache_growth_request();
        if (missing == 0u) r.growth_qualified = false;
        if (missing == 1u) r.device_telemetry_valid = false;
        if (missing == 2u) r.device_budget_bytes = 0u;
        if (missing == 3u) r.device_buffer_limit_bytes = 0u;
        if (missing == 4u) r.next_dispatch_fixed_bytes = 0u;
        const auto p = gpu_paint_plan_working_cache_growth(r);
        require(p.valid && !p.expanded && p.selected_blocks == 192u,
            "optional growth cannot invent device headroom or a next-dispatch proof");
    }
    auto r = cache_growth_request(); r.archive_blocks = 7u; r.draw_reserve_blocks = 7u;
    const auto p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && !p.expanded && p.selected_blocks == 7u,
        "the historical default cannot allocate slots beyond a small real archive");
    sample(metrics, "unknown_device_or_missing_growth_proof_retains_historical_default");
}

void cache_growth_base_and_no_headroom_are_exact(CaseMetrics& metrics)
{
    auto r = cache_growth_request();
    const auto base_bytes = cache_payload(r, 192u);
    r.configured_budget_bytes = r.device_budget_bytes =
        r.checkpoint_existing_bytes + r.checkpoint_destination_fixed_bytes + base_bytes;
    r.next_dispatch_fixed_bytes = r.checkpoint_existing_bytes + r.checkpoint_destination_fixed_bytes;
    const auto p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && !p.expanded && p.selected_blocks == 192u &&
        p.checkpoint_peak_bytes == r.configured_budget_bytes && p.next_dispatch_peak_bytes == r.configured_budget_bytes,
        "zero growth headroom must retain a fitting default without exceeding either peak");
    --r.configured_budget_bytes;
    require(!gpu_paint_plan_working_cache_growth(r).valid,
        "one missing byte in the mandatory checkpoint peak must reject the default");
    r = cache_growth_request(); r.device_telemetry_valid = false; r.device_buffer_limit_bytes = base_bytes - 1u;
    require(!gpu_paint_plan_working_cache_growth(r).valid,
        "unknown telemetry does not waive the known physical buffer limit for default allocation");
    sample(metrics, "default_exact_fit_and_one_byte_shortfall_fail_closed");
}

void cache_growth_partial_slots_respect_device_and_real_demand(CaseMetrics& metrics)
{
    auto r = cache_growth_request(); r.archive_blocks = 1000u; r.packet_blocks = 928u;
    r.configured_budget_bytes = r.device_budget_bytes = 1024u * mib;
    r.device_buffer_limit_bytes = cache_payload(r, 409u);
    auto p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && p.expanded && p.selected_blocks == 409u && p.cache_bytes == r.device_buffer_limit_bytes,
        "a real 928-block demand may grow partially to the exact 409-slot device bound");
    r.packet_blocks = 220u; p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && p.expanded && p.selected_blocks == 236u,
        "partial residency cannot fill unused device headroom beyond packet plus draw demand");
    r.packet_blocks = 0u; p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && !p.expanded && p.selected_blocks == 192u,
        "a full archive that does not fit needs a concrete packet before partial growth");
    sample(metrics, "partial_growth_is_bounded_by_device_and_actual_packet");
}

void cache_growth_overlap_and_next_reserve_are_independent(CaseMetrics& metrics)
{
    auto r = cache_growth_request(); r.archive_blocks = 1000u; r.packet_blocks = 928u;
    r.device_buffer_limit_bytes = 512u * mib;
    r.checkpoint_existing_bytes = r.configured_budget_bytes -
        r.checkpoint_destination_fixed_bytes - cache_payload(r, 300u);
    auto p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && p.expanded && p.selected_blocks == 300u && p.checkpoint_peak_bytes == r.configured_budget_bytes,
        "a retained old cache must constrain the checkpoint old/new overlap independently");
    r.checkpoint_existing_bytes = 0u;
    r.next_dispatch_fixed_bytes = r.configured_budget_bytes - cache_payload(r, 200u);
    p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && p.expanded && p.selected_blocks == 200u && p.next_dispatch_peak_bytes == r.configured_budget_bytes,
        "a cache that fits publication may still be constrained by the next COW/scratch shape");
    r.device_budget_bytes = r.next_dispatch_fixed_bytes + cache_payload(r, 198u);
    p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && p.expanded && p.selected_blocks == 198u,
        "valid device headroom is intersected with configured headroom for growth");
    sample(metrics, "checkpoint_overlap_next_dispatch_and_device_budgets_intersect");
}

void cache_growth_byte_arithmetic_never_wraps(CaseMetrics& metrics)
{
    for (unsigned invalid = 0u; invalid < 6u; ++invalid) {
        auto r = cache_growth_request();
        if (invalid == 0u) r.block_payload_bytes = UINT64_MAX;
        if (invalid == 1u) r.metadata_bytes = UINT64_MAX;
        if (invalid == 2u) r.checkpoint_existing_bytes = UINT64_MAX;
        if (invalid == 3u) r.block_payload_bytes = 0u;
        if (invalid == 4u) r.default_blocks = 0u;
        if (invalid == 5u) r.configured_budget_bytes = 0u;
        require(!gpu_paint_plan_working_cache_growth(r).valid,
            "overflowing mandatory bytes or an invalid mandatory shape cannot produce an allocation");
    }
    auto r = cache_growth_request(); r.next_dispatch_fixed_bytes = UINT64_MAX;
    auto p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && !p.expanded && p.selected_blocks == 192u &&
        !p.next_dispatch_peak_valid && p.next_dispatch_peak_bytes == 0u,
        "optional next-shape overflow must forbid growth and mark its peak unavailable");
    r = cache_growth_request(); r.archive_blocks = UINT32_MAX;
    r.packet_blocks = UINT32_MAX - 1u; r.draw_reserve_blocks = UINT32_MAX;
    r.device_buffer_limit_bytes = cache_payload(r, 409u);
    p = gpu_paint_plan_working_cache_growth(r);
    require(!p.valid, "a huge root cannot wrap its minimum capacity into a usable partial cache");
    r.draw_reserve_blocks = 16u;
    p = gpu_paint_plan_working_cache_growth(r);
    require(p.valid && p.expanded && p.selected_blocks == 409u,
        "packet plus draw demand must use wide arithmetic before clamping");
    sample(metrics, "mandatory_and_optional_cache_byte_overflows_are_distinguished");
}

void immutable_cache_owners_are_counted_once(CaseMetrics& metrics)
{
    constexpr uint64_t source = 48u * mib, retained = 4u * mib, cache = 60u * mib;
    uint64_t bytes = 0u;
    require(gpu_paint_working_immutable_owner_bytes(source, retained, cache, true, bytes) && bytes == source + retained,
        "borrowed cache is already charged by its source owner and must not be counted twice");
    require(gpu_paint_working_immutable_owner_bytes(source, retained, cache, false, bytes) && bytes == source + retained + cache,
        "a checkpoint-owned cache is a distinct physical allocation and must be charged once");
    constexpr uint64_t gap_budget = 80u * mib;
    require(source + retained <= gap_budget && bytes > gap_budget,
        "the omitted-owned-cache peak must demonstrate a real formerly admitted budget gap");
    require(!gpu_paint_working_immutable_owner_bytes(UINT64_MAX, 1u, 0u, true, bytes) && bytes == 0u &&
        !gpu_paint_working_immutable_owner_bytes(UINT64_MAX - 16u, 8u, 9u, false, bytes) && bytes == 0u,
        "owner overflow must clear the output instead of manufacturing residency headroom");
    require(gpu_paint_working_immutable_owner_bytes(5u, 7u, UINT64_MAX, true, bytes) && bytes == 12u,
        "borrowed cache cannot overflow through an allocation that is already charged");
    sample(metrics, "owned_cache_omission_gap_and_borrowed_no_double_charge");
}


constexpr uint32_t full_cow_page_max = 2'097'152u;

GpuPaintPersistentHierarchyWorkingRuntimeReport full_cow_window_report()
{
    GpuPaintPersistentHierarchyWorkingRuntimeReport r;
    r.overflow_flags = kGpuPaintPersistentHierarchyWorkingOverflowCowOverride;
    r.cow_override_page_capacity = r.cow_override_page_count = full_cow_page_max;
    r.cow_root_override_capacity = r.cow_root_override_count = 8u;
    r.slice_segment_count = 32u;
    return r;
}

GpuPaintPersistentHierarchyWorkingGlSet full_cow_window_ready()
{
    GpuPaintPersistentHierarchyWorkingGlSet ready;
    ready.publication_verified = true;
    ready.applied_segment_count = 70u;
    ready.cow_override_page_count = 4096u;
    return ready;
}

void full_cow_checkpoint_precedes_recomputing_the_same_window(CaseMetrics& metrics)
{
    auto r = full_cow_window_report();
    const auto ready = full_cow_window_ready();
    for (const auto slice : {32u, 16u, 8u, 4u, 2u, 1u}) {
        r.slice_segment_count = slice;
        require(gpu_paint_should_checkpoint_full_cow_window_before_slice_reduction(
            r, true, false, false, ready, full_cow_page_max),
            "a nonempty verified Page-native READY must checkpoint at hard COW max before any repeated slice work");
    }
    require(!gpu_paint_should_checkpoint_full_cow_window_before_slice_reduction(
        r, false, false, false, ready, full_cow_page_max),
        "the new scheduling preference must leave the legacy classifier path unchanged");
    require(gpu_paint_should_reduce_persistent_hierarchy_segment_slice(0u,
        kGpuPaintPersistentHierarchyWorkingOverflowCowOverride, 32u),
        "the generic reducer remains available when a caller cannot prove useful checkpoint progress");
    sample(metrics, "hard_max_checkpoints_before_32_to_1_recomputation_chain");
}

void full_cow_checkpoint_needs_an_exhausted_hard_ceiling(CaseMetrics& metrics)
{
    const auto ready = full_cow_window_ready();
    for (unsigned invalid = 0u; invalid < 4u; ++invalid) {
        auto r = full_cow_window_report();
        if (invalid == 0u) r.cow_override_page_capacity = r.cow_override_page_count = full_cow_page_max - 1u;
        if (invalid == 1u) r.cow_override_page_count = full_cow_page_max - 1u;
        if (invalid == 2u) r.cow_override_page_capacity = 0u;
        require(!gpu_paint_should_checkpoint_full_cow_window_before_slice_reduction(
            r, true, false, false, ready, invalid == 3u ? 0u : full_cow_page_max),
            "growable, not-yet-full or unspecified COW ceilings cannot use the hard-max scheduling shortcut");
    }
    sample(metrics, "only_observed_full_non_growable_windows_qualify");
}

void full_cow_checkpoint_cannot_repeat_a_checkpoint_or_stalled_prefix(CaseMetrics& metrics)
{
    const auto r = full_cow_window_report();
    const auto ready = full_cow_window_ready();
    for (const auto flags : {std::pair{true, false}, std::pair{false, true}, std::pair{true, true}})
        require(!gpu_paint_should_checkpoint_full_cow_window_before_slice_reduction(
            r, true, flags.first, flags.second, ready, full_cow_page_max),
            "a failed checkpoint or unchanged archived prefix cannot manufacture another checkpoint as progress");
    sample(metrics, "checkpoint_candidate_and_no_progress_latch_forbid_recursion");
}

void full_cow_checkpoint_requires_real_verified_ready_progress(CaseMetrics& metrics)
{
    const auto r = full_cow_window_report();
    for (unsigned invalid = 0u; invalid < 5u; ++invalid) {
        auto ready = full_cow_window_ready();
        if (invalid == 0u) ready.publication_verified = false;
        if (invalid == 1u) ready.applied_segment_count = 0u;
        if (invalid == 2u) ready.cow_override_page_count = 0u;
        if (invalid == 3u) ready.dispatch_pending = true;
        if (invalid == 4u) ready.work_continuation_pending = true;
        require(!gpu_paint_should_checkpoint_full_cow_window_before_slice_reduction(
            r, true, false, false, ready, full_cow_page_max),
            "empty archived children, unverified input, GPU in-flight and suspended WORK are not a checkpointable READY delta");
    }
    sample(metrics, "empty_unverified_inflight_and_work_prefixes_cannot_checkpoint");
}

void full_cow_checkpoint_cannot_hide_other_shader_failures(CaseMetrics& metrics)
{
    const auto ready = full_cow_window_ready();
    for (unsigned invalid = 0u; invalid < 7u; ++invalid) {
        auto r = full_cow_window_report();
        if (invalid == 0u) r.error_flags = 1u;
        if (invalid == 1u) r.overflow_flags = kGpuPaintPersistentHierarchyWorkingOverflowFrontier;
        if (invalid == 2u) r.overflow_flags |= kGpuPaintPersistentHierarchyWorkingOverflowWork;
        if (invalid == 3u) r.overflow_flags |= kGpuPaintPersistentHierarchyWorkingOverflowFrontier;
        if (invalid == 4u) r.overflow_flags = 0u;
        if (invalid == 5u) r.cow_root_override_capacity = 0u;
        if (invalid == 6u) r.cow_root_override_count = r.cow_root_override_capacity + 1u;
        require(!gpu_paint_should_checkpoint_full_cow_window_before_slice_reduction(
            r, true, false, false, ready, full_cow_page_max),
            "hard errors, WORK/frontier overflow or invalid root directory cannot masquerade as a full COW page window");
    }
    sample(metrics, "cow_pages_are_distinguished_from_root_and_other_gpu_failures");
}


void incremental_patch_fee_matches_the_real_factory(CaseMetrics& metrics)
{
    static_assert(GpuPaintWorkingPageCache::incremental_patch_root_capacity == 65'536u);
    static_assert(GpuPaintWorkingPageCache::incremental_patch_record_words == 6u);
    static_assert(GpuPaintWorkingPageCache::incremental_patch_buffer_bytes == 1'572'864u);
    GpuPaintWorkingPageArchive archive;
    require(GpuPaintWorkingPageCache::incremental_scratch_bytes(archive) == 0u,
        "an unchanged archive allocates no incremental patch SSBO");
    archive.checkpoint_changed_root_indices.push_back(0u);
    require(GpuPaintWorkingPageCache::incremental_scratch_bytes(archive) == 1'572'864u,
        "one changed root still allocates the complete fixed 65536-by-6-word patch buffer");
    archive.checkpoint_changed_root_indices.push_back(1u);
    require(GpuPaintWorkingPageCache::incremental_scratch_bytes(archive) == 1'572'864u,
        "the fixed patch buffer cannot be priced as only the changed-root record count");
    sample(metrics, "incremental_factory_constant_and_zero_changed_fee");
}

void incremental_patch_peak_checks_exact_budget_and_driver_limit(CaseMetrics& metrics)
{
    constexpr uint64_t persistent = 96u * mib;
    constexpr uint64_t patch = GpuPaintWorkingPageCache::incremental_patch_buffer_bytes;
    uint64_t peak = 0u;
    require(gpu_paint_working_cache_incremental_peak_fits(persistent, patch,
        persistent + patch, patch, peak) && peak == persistent + patch,
        "incremental construction may use an exact overlapping peak fit");
    require(!gpu_paint_working_cache_incremental_peak_fits(persistent, patch,
        persistent + patch - 1u, patch, peak) && peak == persistent + patch,
        "one missing byte must reject incremental construction while reporting its complete peak");
    require(!gpu_paint_working_cache_incremental_peak_fits(persistent, patch,
        persistent + patch, patch - 1u, peak) && peak == persistent + patch,
        "the transient patch SSBO must independently satisfy the real driver limit");
    require(!gpu_paint_working_cache_incremental_peak_fits(UINT64_MAX - patch + 1u,
        patch, UINT64_MAX, UINT64_MAX, peak) && peak == 0u,
        "overflow cannot wrap a construction peak into available budget");
    sample(metrics, "construction_exact_fit_one_byte_short_driver_and_overflow");
}

void incremental_patch_is_not_retained_or_next_dispatch_residency(CaseMetrics& metrics)
{
    uint64_t peak = UINT64_MAX;
    require(gpu_paint_working_cache_incremental_peak_fits(96u * mib, 0u, 96u * mib, 0u, peak) &&
        peak == 96u * mib,
        "a zero-change construction needs neither patch allocation nor a patch driver limit");
    const auto request = cache_growth_request();
    const auto plan = gpu_paint_plan_working_cache_growth(request);
    const auto patch = GpuPaintWorkingPageCache::incremental_patch_buffer_bytes;
    require(plan.valid && plan.expanded &&
        !gpu_paint_working_cache_incremental_peak_fits(plan.checkpoint_peak_bytes,
            patch, plan.checkpoint_peak_bytes + patch - 1u, patch, peak) &&
        plan.next_dispatch_peak_bytes == request.next_dispatch_fixed_bytes + plan.cache_bytes &&
        plan.next_dispatch_peak_bytes != request.next_dispatch_fixed_bytes + plan.cache_bytes + patch,
        "optional incremental rejection must not charge temporary patch memory to persistent cache or next-dispatch reserve");
    sample(metrics, "patch_is_only_the_incremental_construction_overlap");
}

void smaller_slice_uses_new_roots_without_discarding_large_history(CaseMetrics& metrics)
{
    constexpr uint32_t history_roots = 1'200'000u, new_roots = 1200u, current = 2'560'000u;
    GpuPaintPersistentHierarchyWorkingWire wire;
    wire.roots.resize(history_roots + new_roots);
    wire.segments.resize(2u);
    for (uint32_t i = 0u; i < history_roots; ++i) wire.roots[i].facet_id = i;
    for (uint32_t i = 0u; i < new_roots; ++i) wire.roots[history_roots + i].facet_id = i;
    wire.segments[0].root_count = history_roots;
    wire.segments[1].root_offset = history_roots;
    wire.segments[1].root_count = new_roots;
    uint32_t count = 0u;
    require(gpu_paint_working_new_slice_root_count(wire, 1u, 2u, count) && count == new_roots,
        "the retry frontier bound must count the new 1200-root slice rather than its 1.2M retained history");
    uint32_t cold_count = 0u;
    require(gpu_paint_working_new_slice_root_count(wire, 0u, 2u, cold_count) &&
        cold_count == history_roots + new_roots,
        "cold FULL must count all 1201200 roots rather than borrow the READY-only suffix bound");
    constexpr uint64_t scratch = uint64_t(current) * frontier_bytes + 80u * mib;
    constexpr uint64_t residency = scratch + 96u * mib;
    require(gpu_paint_reduced_slice_frontier_capacity(32u, 16u, current, 65'536u,
        history_roots, scratch, 256u * mib, residency, 512u * mib) == 0u,
        "the former cumulative-history floor must reproduce a false budget rejection");
    const auto selected = gpu_paint_reduced_slice_frontier_capacity(32u, 16u, current, 65'536u,
        count, scratch, 256u * mib, residency, 512u * mib);
    check_fits(selected, current, new_roots, scratch, 256u * mib, residency, 512u * mib);
    require(wire.roots.size() == history_roots + new_roots && wire.segments.size() == 2u &&
        wire.segments[1].root_offset == history_roots && wire.roots[history_roots - 1u].facet_id == history_roots - 1u,
        "frontier planning cannot retire, mutate or stop charging the accepted geometry history");
    std::cout << "RetryRootFloor retained_history_roots=" << history_roots << " new_slice_roots=" << count
        << " retained_root_payload_bytes=" << wire.roots.size() * sizeof(wire.roots.front())
        << " selected_frontier=" << selected << " scratch_budget_bytes=" << 256u * mib << '\n';
    sample(metrics, "large_real_wire_history_retained_while_new_slice_frontier_fits");
}

void cold_full_replay_and_same_slice_keep_the_required_root_floor(CaseMetrics& metrics)
{
    auto wire = facet_wire({{0u, 1u}, {2u}, {3u, 4u}});
    uint32_t count = 0u;
    require(gpu_paint_working_new_slice_root_count(wire, 0u, 3u, count) && count == 5u,
        "cold FULL traversal starts at zero and still counts all accepted prefix roots");
    require(gpu_paint_working_new_slice_root_count(wire, 2u, 3u, count) && count == 2u,
        "only a verified applied prefix permits a suffix-only traversal bound");
    constexpr uint64_t scratch = 8192u * frontier_bytes + 1024u;
    require(gpu_paint_reduced_slice_frontier_capacity(1u, 1u, 8192u, 1024u, count,
        scratch, 256u * 1024u, scratch, mib) == 0u,
        "a smaller root count does not revoke the same slice's real overflow floor");
    sample(metrics, "cold_full_prefix_and_observed_same_slice_demand_preserved");
}

void new_slice_root_spans_and_zero_floor_fail_closed(CaseMetrics& metrics)
{
    const auto original = facet_wire({{0u}, {1u}, {2u}});
    uint32_t count = UINT32_MAX;
    for (const auto range : {std::pair{0u, 0u}, std::pair{2u, 1u}, std::pair{0u, 4u},
            std::pair{UINT32_MAX, UINT32_MAX}})
        require(!gpu_paint_working_new_slice_root_count(original, range.first, range.second, count) && count == 0u,
            "invalid retry descriptor ranges must clear the frontier root count");
    for (const auto shape : {std::pair{UINT32_MAX, 1u}, std::pair{2u, 2u}, std::pair{1u, UINT32_MAX}}) {
        auto wire = original;
        wire.segments[1].root_offset = shape.first; wire.segments[1].root_count = shape.second;
        require(!gpu_paint_working_new_slice_root_count(wire, 1u, 2u, count) && count == 0u,
            "invalid new root spans cannot become an artificial small frontier");
    }
    auto empty = original; empty.segments[1].root_count = 0u;
    require(gpu_paint_working_new_slice_root_count(empty, 1u, 2u, count) && count == 0u &&
        gpu_paint_reduced_slice_frontier_capacity(2u, 1u, 8192u, 1024u, count,
            8192u * frontier_bytes, mib, 8192u * frontier_bytes, mib) == 0u,
        "a zero-root descriptor cannot authorize a zero-floor frontier retry");
    sample(metrics, "invalid_new_spans_and_zero_root_retry_keep_fail_closed_admission");
}


} // namespace

int main(int argc, char** argv)
{
    if (argc != 1 && (argc != 3 || std::string(argv[1]) != "--metrics")) {
        std::cerr << "usage: gpu_paint_cone_penup_scratch_recovery_tests [--metrics path.json]\n";
        return 2;
    }
    const std::filesystem::path output = argc == 3 ? argv[2] : "gpu_paint_cone_penup_scratch_recovery_metrics.json";
    GpuPaintTest::RegressionMetrics report("gpu_paint_cone_penup_scratch_recovery",
        "CPU production checkpoint-progress, smaller-slice frontier, independent-facet and ordered32 Brush batching, and checked cache growth/immutable ownership policies with logged cone capacities, unchanged budgets and real frozen input queue; CPU process/paint-host/queue ledgers only, no wx events, actual cone raycast, GL dispatch, VRAM or interactive latency measurement. Real GL execution is covered separately by gpu_paint_working_page_cache_gl.");
    report.run("materialized_one_segment_overlap_cannot_checkpoint_again", materialized_empty_prefix);
    report.run("fresh_ready_and_retirable_wire_keep_checkpoint_recovery", useful_checkpoint_guards);
    report.run("only_sealed_operation_histories_may_retire", history_retirement_requires_a_coverage_seal);
    report.run("materialized_brush_prefix_keeps_all_accepted_geometry", materialized_brush_history_is_not_retirable);
    report.run("logged_2560000_frontier_fits_unchanged_256MiB_scratch", logged_frontier_budget);
    report.run("scratch_and_residency_budgets_are_intersected", residency_is_independent);
    report.run("preferred_frontier_cannot_discard_initial_roots", initial_roots_are_a_floor);
    report.run("same_slice_keeps_overflow_observed_frontier_demand", same_slice_keeps_observed_demand);
    report.run("invalid_slices_cannot_shrink_frontier", invalid_shapes_keep_current_preference);
    report.run("true_fixed_cost_and_root_floor_shortfalls_still_reject", true_shortfall_stays_rejected);
    report.run("capacity_and_byte_arithmetic_cannot_underflow_or_wrap", address_arithmetic_is_checked);
    report.run("budget_recovery_retains_frozen_queue_and_releases_ledger", queue_input_is_retained_and_released);

    report.run("facet_batch_keeps_longest_original_descriptor_prefix", facet_batch_keeps_longest_original_prefix);
    report.run("independent_multi_root_facets_remain_parallel", independent_facets_keep_parallel_multi_root_batches);
    report.run("facet_batch_conflicts_only_with_new_operations", facet_batch_only_conflicts_with_new_descriptors);
    report.run("duplicate_facet_inside_one_descriptor_is_invalid", duplicate_roots_in_one_descriptor_are_invalid);
    report.run("empty_and_invalid_descriptor_ranges_fail_closed", empty_and_invalid_batch_ranges_are_rejected);
    report.run("facet_batch_root_spans_and_counts_are_checked", facet_batch_root_spans_are_checked);
    report.run("facet_batch_ids_and_mixed_operations_fail_closed", facet_batch_ids_and_operations_fail_closed);
    report.run("height_and_region_keep_original_quantum_without_workspace", non_brush_batching_remains_unchanged);
    report.run("facet_workspace_uses_host_budget_and_releases_on_failure", facet_workspace_is_accounted_and_released);
    report.run("ordered_packet_cap32_preserves_absolute_bit31_and_oracle", ordered_packet_keeps_absolute_range_and_bit31);
    report.run("explicit_ordered64_preserves_absolute_bit63_and_legacy_modes", explicit_wide_packet_keeps_absolute_range_and_legacy_modes);
    report.run("ordered_packet_invalid_inputs_release_workspace", ordered_packet_invalid_inputs_fail_closed);
    report.run("ordered_partial_packet_and_non_brush_keep_contract", ordered_tail_and_other_operations_keep_their_contract);
    report.run("cache_growth_full_archive_charges_both_physical_phases", cache_growth_prefers_full_archive_when_both_phases_fit);
    report.run("cache_growth_large_root_requires_usable_capacity", cache_growth_large_root_requires_a_usable_cache);
    report.run("cache_growth_unknown_device_keeps_default", cache_growth_unknown_telemetry_keeps_default);
    report.run("cache_default_exact_fit_and_no_headroom_are_checked", cache_growth_base_and_no_headroom_are_exact);
    report.run("cache_partial_growth_follows_device_limit_and_real_demand", cache_growth_partial_slots_respect_device_and_real_demand);
    report.run("cache_old_new_overlap_and_next_shape_budgets_intersect", cache_growth_overlap_and_next_reserve_are_independent);
    report.run("cache_byte_arithmetic_cannot_wrap_into_headroom", cache_growth_byte_arithmetic_never_wraps);
    report.run("immutable_owned_cache_is_charged_once_and_borrowed_is_not_doubled", immutable_cache_owners_are_counted_once);
    report.run("full_cow_hard_max_checkpoints_before_recomputing_slices", full_cow_checkpoint_precedes_recomputing_the_same_window);
    report.run("full_cow_checkpoint_needs_an_exhausted_hard_ceiling", full_cow_checkpoint_needs_an_exhausted_hard_ceiling);
    report.run("full_cow_checkpoint_never_repeats_stalled_archived_prefix", full_cow_checkpoint_cannot_repeat_a_checkpoint_or_stalled_prefix);
    report.run("full_cow_checkpoint_requires_verified_nonempty_ready_without_work", full_cow_checkpoint_requires_real_verified_ready_progress);
    report.run("full_cow_checkpoint_cannot_hide_root_or_other_gpu_failures", full_cow_checkpoint_cannot_hide_other_shader_failures);
    report.run("incremental_patch_fee_matches_actual_factory_allocation", incremental_patch_fee_matches_the_real_factory);
    report.run("incremental_patch_peak_exact_budget_driver_and_overflow", incremental_patch_peak_checks_exact_budget_and_driver_limit);
    report.run("incremental_patch_is_not_retained_or_next_dispatch_bytes", incremental_patch_is_not_retained_or_next_dispatch_residency);
    report.run("new_slice_frontier_fits_without_discarding_1200000_history_roots", smaller_slice_uses_new_roots_without_discarding_large_history);
    report.run("cold_full_and_same_slice_preserve_real_root_floor", cold_full_replay_and_same_slice_keep_the_required_root_floor);
    report.run("new_slice_invalid_root_spans_and_zero_floor_fail_closed", new_slice_root_spans_and_zero_floor_fail_closed);
    try { report.write(output); }
    catch (const std::exception& error) { std::cerr << "FAIL metrics: " << error.what() << '\n'; return 1; }
    std::cout << "Metrics: " << output.string() << '\n';
    return report.passed() ? 0 : 1;
}
