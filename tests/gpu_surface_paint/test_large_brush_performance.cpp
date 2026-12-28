#include "slic3r/GUI/GpuSurfacePaint/Working/BrushFacetBatchPolicy.hpp"
#include "RegressionMetrics.hpp"
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace {
using Semantics = GpuPaintBrushBatchSemantics;
using Wire = GpuPaintPersistentHierarchyWorkingWire;
constexpr uint32_t large_roots = 8'461'756u;
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }

Wire distinct_wire(uint32_t count)
{
    Wire wire;
    wire.segments.resize(count); wire.roots.resize(count);
    for (uint32_t i = 0u; i < count; ++i) {
        wire.segments[i].operation = uint32_t(GpuPaintWorkingOperation::Brush);
        wire.segments[i].root_offset = i; wire.segments[i].root_count = 1u;
        wire.roots[i].facet_id = i;
    }
    return wire;
}

bool same_payload(const Wire& a, const Wire& b)
{
    return a.abi_version == b.abi_version && a.target_state == b.target_state &&
        a.segments.size() == b.segments.size() && a.roots.size() == b.roots.size() &&
        a.prefix_payload_hashes == b.prefix_payload_hashes &&
        std::memcmp(a.segments.data(), b.segments.data(), a.segments.size() * sizeof(a.segments.front())) == 0 &&
        std::memcmp(a.roots.data(), b.roots.data(), a.roots.size() * sizeof(a.roots.front())) == 0;
}

void distinct_full_packet(GpuPaintTest::CaseMetrics& metrics, bool legacy)
{
    for (uint32_t count : {8192u, 32768u}) {
        const auto wire = distinct_wire(count), before = wire;
        const auto used = surface_paint_host_memory().stats().used_bytes;
        SurfacePaintHostMemoryScope quota(2u << 20u);
        const auto plan = gpu_paint_plan_brush_facet_batch(wire, 0u, count, large_roots,
            legacy ? Semantics::OrderedPredicates32 : Semantics::Adaptive);
        std::cout << "LargeBrushPacket mode=" << (legacy ? "legacy_ordered32" : "adaptive")
            << " source_roots=" << large_roots << " distinct_descriptors=" << count
            << " accepted_prefix=" << plan.target_segment_count << " ordered=" << plan.ordered_predicates
            << " inspected_roots=" << plan.inspected_root_count << " workspace_payload=" << plan.workspace_payload_bytes
            << " workspace_peak=" << quota.peak_bytes << '\n';
        require(plan.valid && plan.target_segment_count == count,
            "LEGACY_DISTINCT_BRUSH_32_CAP_RED: a complete independent packet must advance beyond the ordered32 cap");
        require(!plan.ordered_predicates && plan.inspected_root_count == count &&
            plan.workspace_payload_bytes == uint64_t(count) * 8u && quota.used_bytes == 0u &&
            quota.peak_bytes >= plan.workspace_payload_bytes && quota.peak_bytes <= plan.workspace_payload_bytes + 1024u &&
            surface_paint_host_memory().stats().used_bytes == used && same_payload(wire, before),
            "adaptive independent proof must inspect the whole immutable packet with one bounded released workspace");
        metrics.sample_host(count == 8192u ? "8192_distinct_full_packet" : "32768_distinct_full_packet", used + quota.peak_bytes);
    }
}

void repeated_boundaries(GpuPaintTest::CaseMetrics& metrics)
{
    for (uint32_t repeat_at : {1u, 30u, 31u, 32u, 8191u}) {
        auto wire = distinct_wire(8192u); wire.roots[repeat_at].facet_id = 0u;
        const auto before = wire;
        const auto plan = gpu_paint_plan_brush_facet_batch(wire, 0u, 8192u, large_roots, Semantics::Adaptive);
        const uint32_t independent = repeat_at;
        const uint32_t expected = std::max(32u, independent);
        require(plan.valid && plan.target_segment_count == expected && plan.inspected_root_count == 8192u &&
            plan.ordered_predicates == (32u > independent) && same_payload(wire, before),
            "adaptive mode must choose the longer original prefix and prefer independent mode on a 32-descriptor tie");
    }
    auto repeated = distinct_wire(112u);
    for (auto& root : repeated.roots) root.facet_id = 0u;
    const auto absolute = gpu_paint_plan_brush_facet_batch(repeated, 70u, 112u, 1u, Semantics::Adaptive);
    require(absolute.valid && absolute.ordered_predicates && absolute.target_segment_count == 102u &&
        absolute.inspected_root_count == 42u, "repeated-facet adaptive packet must retain the absolute 70-to-102 ordered prefix");
    for (uint32_t count : {1u, 2u, 31u, 32u}) {
        const auto wire = distinct_wire(count);
        const auto plan = gpu_paint_plan_brush_facet_batch(wire, 0u, count, count, Semantics::Adaptive);
        require(plan.valid && plan.target_segment_count == count && !plan.ordered_predicates,
            "single/short disjoint packets must use independent semantics on a tie");
    }
    metrics.sample("repeat_positions_2_31_32_33_last_and_absolute_indices");
}

void full_packet_validation(GpuPaintTest::CaseMetrics& metrics)
{
    for (unsigned mutation = 0u; mutation < 6u; ++mutation) {
        auto wire = distinct_wire(8192u); wire.roots[1u].facet_id = 0u; // A short ordered candidate exists.
        if (mutation == 0u) wire.roots.back().facet_id = large_roots;
        if (mutation == 1u) wire.segments.back().root_offset = UINT32_MAX;
        if (mutation == 2u) wire.segments.back().root_count = UINT32_MAX;
        if (mutation == 3u) wire.segments.back().root_count = 0u;
        if (mutation == 4u) wire.segments.back().operation = uint32_t(GpuPaintWorkingOperation::HeightRange);
        if (mutation == 5u) { wire.roots.push_back(wire.roots.back()); wire.segments.back().root_count = 2u; }
        const auto before = wire;
        const auto used = surface_paint_host_memory().stats().used_bytes;
        require(!gpu_paint_plan_brush_facet_batch(wire, 0u, 8192u, large_roots, Semantics::Adaptive).valid &&
            same_payload(wire, before) && surface_paint_host_memory().stats().used_bytes == used,
            "a malformed final descriptor/member must reject the entire adaptive packet even when its first 32 predicates are legal");
    }
    const auto wire = distinct_wire(4u);
    for (auto semantics : {Semantics(5u), Semantics(255u)})
        require(!gpu_paint_plan_brush_facet_batch(wire, 0u, 4u, 4u, semantics).valid,
            "unknown semantics5 and255 must fail closed after wide modes take enum values3 and4");
    for (auto range : {std::pair{0u,0u}, std::pair{3u,2u}, std::pair{0u,5u}})
        require(!gpu_paint_plan_brush_facet_batch(wire, range.first, range.second, 4u, Semantics::Adaptive).valid,
            "invalid adaptive ranges cannot acquire a batch");
    metrics.sample("complete_packet_tail_validation_and_rejection_atomicity");
}

void irregular_multi_root_and_non_brush(GpuPaintTest::CaseMetrics& metrics)
{
    auto wire = distinct_wire(40u);
    // Distinct descriptors need not have adjacent storage to retain independent semantics.
    std::swap(wire.segments[0].root_offset, wire.segments[1].root_offset);
    const auto independent = gpu_paint_plan_brush_facet_batch(wire, 0u, 40u, 40u, Semantics::Adaptive);
    require(independent.valid && independent.target_segment_count == 40u && !independent.ordered_predicates,
        "irregular disjoint storage must preserve the complete independent packet");
    wire.roots[10].facet_id = wire.roots[0].facet_id;
    const auto short_independent = gpu_paint_plan_brush_facet_batch(wire, 0u, 40u, 40u, Semantics::Adaptive);
    require(short_independent.valid && short_independent.target_segment_count == 10u && !short_independent.ordered_predicates,
        "noncontiguous ordered root spans must not be fused even when ordered32 would otherwise be longer");
    for (auto operation : {GpuPaintWorkingOperation::HeightRange, GpuPaintWorkingOperation::RegionCells}) {
        auto other = distinct_wire(40u);
        for (auto& descriptor : other.segments) descriptor.operation = uint32_t(operation);
        SurfacePaintHostMemoryScope zero(0u);
        const auto plan = gpu_paint_plan_brush_facet_batch(other, 1u, 40u, 40u, Semantics::Adaptive);
        require(plan.valid && plan.target_segment_count == 40u && !plan.ordered_predicates &&
            plan.workspace_payload_bytes == 0u && zero.peak_bytes == 0u,
            "Height/Region must retain their own quantum and acquire no Brush workspace");
    }
    metrics.sample("irregular_independent_and_non_brush_contracts_preserved");
}

void host_budget_failure_is_atomic(GpuPaintTest::CaseMetrics& metrics)
{
    const auto wire = distinct_wire(32768u), before_wire = wire;
    const auto before = surface_paint_host_memory().stats();
    {
        SurfacePaintHostMemoryScope zero(0u);
        bool rejected = false;
        try { (void)gpu_paint_plan_brush_facet_batch(wire, 0u, 32768u, large_roots, Semantics::Adaptive); }
        catch (const SurfacePaintHostMemoryScopeExceeded&) { rejected = true; }
        require(rejected && zero.used_bytes == 0u && zero.rejected_bytes > 0u && same_payload(wire, before_wire),
            "private host denial must preserve all accepted input without a partial adaptive prefix");
    }
    struct Restore { uint64_t bytes; ~Restore() { surface_paint_host_memory().set_limit(bytes); } } restore{before.limit_bytes};
    surface_paint_host_memory().set_limit(before.used_bytes);
    bool rejected = false;
    try { (void)gpu_paint_plan_brush_facet_batch(wire, 0u, 32768u, large_roots, Semantics::Adaptive); }
    catch (const SurfacePaintHostMemoryExceeded&) { rejected = true; }
    const auto after = surface_paint_host_memory().stats();
    require(rejected && after.used_bytes == before.used_bytes && after.by_kind == before.by_kind && same_payload(wire, before_wire),
        "global host denial must retain wire bytes and release all temporary workspace");
    surface_paint_host_memory().set_limit(restore.bytes);
    metrics.sample_host("private_and_global_workspace_denial_preserve_input", before.used_bytes);
}
} // namespace

int main(int argc, char** argv)
{
    bool legacy = false; std::string output;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--legacy-ordered-red") legacy = true;
        else if (arg == "--metrics" && i + 1 < argc) output = argv[++i];
        else { std::cerr << "unknown argument: " << arg << '\n'; return 2; }
    }
    GpuPaintTest::RegressionMetrics metrics("large_brush_performance_cpu",
        "real production adaptive packet planner on immutable wire; hard descriptor/workspace gates; CPU process and paint host memory, no GL or actual 8M source geometry");
    metrics.run("distinct_8192_and_32768_keep_full_independent_quantum", [&](auto& sample) { distinct_full_packet(sample, legacy); });
    if (metrics.passed() && !legacy) {
        metrics.run("repeat_boundaries_tie_single_and_absolute_ordered_packet", repeated_boundaries);
        metrics.run("complete_packet_tail_validation_rejects_atomically", full_packet_validation);
        metrics.run("irregular_independent_and_non_brush_semantics", irregular_multi_root_and_non_brush);
        metrics.run("host_budget_denial_preserves_complete_input", host_budget_failure_is_atomic);
    }
    if (!output.empty()) metrics.write(output);
    return metrics.passed() ? 0 : 1;
}
