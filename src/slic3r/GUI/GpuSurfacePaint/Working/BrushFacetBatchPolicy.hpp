#ifndef slic3r_GUI_GpuPaintBrushFacetBatchPolicy_hpp_
#define slic3r_GUI_GpuPaintBrushFacetBatchPolicy_hpp_

#include "PersistentHierarchyWorking.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace Slic3r::GUI {

enum class GpuPaintBrushBatchSemantics {
    IndependentFacets = 0,
    OrderedPredicates32 = 1,
    Adaptive = 2,
    OrderedPredicates64 = 3,
    Adaptive64 = 4
};

// Explicit wide modes preserve the old ordered32 cap and full independent
// prefixes in existing modes. The
// runtime may select them only with its paired wide frontier protocol.
inline constexpr uint32_t kGpuPaintOrderedBrushWideBatchMaxSegments = 64u;

struct GpuPaintBrushFacetBatchPlan {
    bool valid = false;
    bool ordered_predicates = false;
    uint32_t target_segment_count = 0u;
    uint32_t inspected_root_count = 0u;
    uint64_t workspace_payload_bytes = 0u;
    uint32_t conflicting_facet = UINT32_MAX;
};

// The reference path dispatches independent facets together. Qualified mode-2
// Brush may instead execute up to 32 ordered predicates in one tree traversal.
// Adaptive proves the independent prefix across the full proposed packet and
// keeps ordered predicates only when their bounded prefix is strictly larger.
// Ties use independent facets. All modes retain original descriptor order and
// do not change the runtime's adaptive limit.
// Temporary storage is bounded by the existing wire root quota and charged to
// the paint host ledger. Allocation failure propagates before GPU mutation.
inline GpuPaintBrushFacetBatchPlan gpu_paint_plan_brush_facet_batch(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t applied_segment_count, uint32_t proposed_target_segment_count,
    uint32_t source_root_count,
    GpuPaintBrushBatchSemantics semantics = GpuPaintBrushBatchSemantics::IndependentFacets)
{
    GpuPaintBrushFacetBatchPlan plan;
    if ((semantics != GpuPaintBrushBatchSemantics::IndependentFacets &&
         semantics != GpuPaintBrushBatchSemantics::OrderedPredicates32 &&
         semantics != GpuPaintBrushBatchSemantics::Adaptive &&
         semantics != GpuPaintBrushBatchSemantics::OrderedPredicates64 &&
         semantics != GpuPaintBrushBatchSemantics::Adaptive64) ||
        source_root_count == 0u || applied_segment_count >= proposed_target_segment_count ||
        proposed_target_segment_count > wire.segments.size())
        return plan;
    const auto operation = static_cast<GpuPaintWorkingOperation>(wire.segments.front().operation);
    if (operation == GpuPaintWorkingOperation::HeightRange ||
        operation == GpuPaintWorkingOperation::RegionCells) {
        plan.valid = true;
        plan.target_segment_count = proposed_target_segment_count;
        return plan;
    }
    if (operation != GpuPaintWorkingOperation::Brush)
        return plan;

    const bool ordered_requested = semantics == GpuPaintBrushBatchSemantics::OrderedPredicates32 ||
        semantics == GpuPaintBrushBatchSemantics::OrderedPredicates64;
    const bool adaptive = semantics == GpuPaintBrushBatchSemantics::Adaptive ||
        semantics == GpuPaintBrushBatchSemantics::Adaptive64;
    const bool wide = semantics == GpuPaintBrushBatchSemantics::OrderedPredicates64 ||
        semantics == GpuPaintBrushBatchSemantics::Adaptive64;
    const uint32_t ordered_limit = wide ? kGpuPaintOrderedBrushWideBatchMaxSegments :
        kGpuPaintOrderedBrushBatchMaxSegments;
    const uint32_t ordered_target = applied_segment_count +
        std::min(ordered_limit,
            proposed_target_segment_count - applied_segment_count);
    const uint32_t inspected_target = ordered_requested ? ordered_target : proposed_target_segment_count;
    bool ordered_prefix_contiguous = true;
    uint64_t expected_root_offset = applied_segment_count == 0u ? 0u :
        uint64_t(wire.segments[applied_segment_count - 1u].root_offset) +
            wire.segments[applied_segment_count - 1u].root_count;
    uint64_t root_count = 0u;
    for (uint32_t i = applied_segment_count; i < inspected_target; ++i) {
        const auto& segment = wire.segments[i];
        if (segment.operation != uint32_t(GpuPaintWorkingOperation::Brush) ||
            segment.root_count == 0u || segment.root_offset > wire.roots.size() ||
            segment.root_count > wire.roots.size() - segment.root_offset ||
            !gpu_paint_working_root_count_fits(operation, root_count, segment.root_count) ||
            (ordered_requested && segment.root_offset != expected_root_offset))
            return plan;
        if (i < ordered_target && segment.root_offset != expected_root_offset)
            ordered_prefix_contiguous = false;
        expected_root_offset = uint64_t(segment.root_offset) + segment.root_count;
        root_count += segment.root_count;
    }
    struct FacetDescriptor {
        uint32_t facet, descriptor;
    };
    static_assert(sizeof(FacetDescriptor) == 8u);
    SurfacePaintHostVector<FacetDescriptor> workspace;
    workspace.reserve(static_cast<size_t>(root_count));
    for (uint32_t i = applied_segment_count; i < inspected_target; ++i) {
        const auto& segment = wire.segments[i];
        for (uint32_t r = 0u; r < segment.root_count; ++r) {
            const auto facet = wire.roots[size_t(segment.root_offset) + r].facet_id;
            if (facet >= source_root_count)
                return plan;
            workspace.push_back({facet, i});
        }
    }
    std::sort(workspace.begin(), workspace.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.facet < rhs.facet ||
            (lhs.facet == rhs.facet && lhs.descriptor < rhs.descriptor);
    });
    uint32_t target = inspected_target;
    for (size_t i = 1u; i < workspace.size(); ++i) {
        if (workspace[i - 1u].facet != workspace[i].facet)
            continue;
        // Input construction promises each descriptor owns unique roots.
        if (workspace[i - 1u].descriptor == workspace[i].descriptor)
            return plan;
        if (!ordered_requested && workspace[i].descriptor < target) {
            target = workspace[i].descriptor;
            plan.conflicting_facet = workspace[i].facet;
        }
    }
    // Reuse the complete validation workspace: a disjoint large packet needs
    // neither a second allocation nor an artificial 32-descriptor cap.
    // Irregular independent wires cannot qualify ordered append-arena masks.
    const bool ordered = ordered_requested ||
        (adaptive && ordered_prefix_contiguous && ordered_target > target);
    if (ordered) target = ordered_target;
    plan.valid = true;
    plan.ordered_predicates = ordered && target - applied_segment_count > 1u;
    plan.target_segment_count = target;
    plan.inspected_root_count = uint32_t(root_count);
    plan.workspace_payload_bytes = uint64_t(workspace.capacity()) * sizeof(FacetDescriptor);
    return plan;
}

} // namespace Slic3r::GUI
#endif
