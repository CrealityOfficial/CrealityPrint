#include "HeightRange.hpp"
#include "../Archive/WorkingPageArchive.hpp"
#include "../Working/StrokePipeline.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <new>
#include <unordered_set>
#include <utility>

namespace Slic3r::GUI {
namespace {
using HeightDependencyFacets = SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Scratch>;
bool height_whole_root_proof(const GpuPaintSparseFixedPointRootGpuRecord& root,
                             uint32_t inside_radius, uint32_t outside_radius)
{
    const int64_t lo = std::min({root.az, root.bz, root.cz});
    const int64_t hi = std::max({root.az, root.bz, root.cz});
    return hi < -int64_t(outside_radius) || lo > int64_t(outside_radius) ||
        (lo >= -int64_t(inside_radius) && hi <= int64_t(inside_radius));
}

uint64_t height_root_work(const GpuPaintSparseFixedPointRootGpuRecord& root,
                         uint32_t inside_radius, uint32_t outside_radius,
                         uint32_t precision_edge_limit, uint32_t max_lod)
{
    const int64_t lo = std::min({root.az, root.bz, root.cz});
    const int64_t hi = std::max({root.az, root.bz, root.cz});
    if (height_whole_root_proof(root, inside_radius, outside_radius)) return 1u;
    uint64_t span = uint64_t(hi - lo);
    uint32_t depth = 0u;
    while (span > precision_edge_limit && depth < max_lod) {
        span = (span + 1u) / 2u;
        ++depth;
    }
    // Both height planes cut O(2^depth) cells, even in a near-zero-area sliver.
    const uint64_t planes = uint64_t(lo <= int64_t(outside_radius) && hi >= int64_t(inside_radius)) +
        uint64_t(lo <= -int64_t(inside_radius) && hi >= -int64_t(outside_radius));
    return 1u + 16u * std::max<uint64_t>(1u, planes) * ((uint64_t(1u) << depth) - 1u);
}

bool height_descriptor_valid(const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord& descriptor)
{
    return descriptor.operation == uint32_t(GpuPaintWorkingOperation::HeightRange) &&
        descriptor.relation_dimensions == 3u && descriptor.inside_proof_enabled == 1u &&
        descriptor.inside_radius_q <= descriptor.outside_radius_q &&
        descriptor.outside_radius_q <= uint32_t(kGpuPaintSparseFixedPointCoordinateLimit) &&
        descriptor.precision_edge_limit_q != 0u && descriptor.max_lod <= kSurfacePaintMaxLevel;
}

bool collect_height_dependency_growth_facets(
    const GpuPaintPersistentHierarchyWorkingWire* predecessor,
    HeightDependencyFacets& uncertain, HeightDependencyFacets& covered)
{
    if (!predecessor || predecessor->segments.empty() ||
        predecessor->abi_version != kGpuPaintPersistentHierarchyWorkingAbiVersion ||
        !surface_paint_state_code_is_valid(predecessor->target_state))
        return false;
    size_t root_end = 0u;
    for (const auto& descriptor : predecessor->segments) {
        if (!height_descriptor_valid(descriptor) || descriptor.root_count == 0u ||
            descriptor.target_state != predecessor->target_state || descriptor.reserved2 != 0u ||
            descriptor.root_offset != root_end || descriptor.root_offset > predecessor->roots.size() ||
            descriptor.root_count > predecessor->roots.size() - descriptor.root_offset)
            return false;
        for (uint32_t i = 0u; i < descriptor.root_count; ++i) {
            const auto& root = predecessor->roots[size_t(descriptor.root_offset) + i];
            if (!gpu_paint_sparse_fixed_point_root_is_valid(root) ||
                (i != 0u && predecessor->roots[size_t(descriptor.root_offset) + i - 1u].facet_id >= root.facet_id))
                return false;
            // Match the shader's Height INSIDE predicate on the original
            // fixed-point coordinates. OUTSIDE and boundary are not coverage.
            if (root.facet_id / 32u < covered.size() && root.clip_enabled == 0u &&
                std::min({root.az, root.bz, root.cz}) >= -int32_t(descriptor.inside_radius_q) &&
                std::max({root.az, root.bz, root.cz}) <= int32_t(descriptor.inside_radius_q))
                covered[root.facet_id / 32u] |= 1u << (root.facet_id % 32u);
            // A work estimate of one can also mean a depth-zero boundary.
            // Only the exact whole-root relation proves non-growing dependencies.
            if (!height_whole_root_proof(root, descriptor.inside_radius_q, descriptor.outside_radius_q))
                uncertain.push_back(root.facet_id);
        }
        root_end += descriptor.root_count;
    }
    if (root_end != predecessor->roots.size()) return false;
    std::sort(uncertain.begin(), uncertain.end());
    uncertain.erase(std::unique(uncertain.begin(), uncertain.end()), uncertain.end());
    return true;
}
// Facets have already been checked unique within this input. Every batch keeps
// its frozen contract and canonical root order; no other input crosses it.
// Accept reordering only when exact dependency sets predict fewer windows at
// the same pin budget. The estimate never authorizes releasing existing pins.
void order_height_batches_by_page_locality(
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& batches,
    const GpuPaintHeightRangePageBudget* budget,
    GpuPaintHeightRangeBatchReport& report)
{
    if (!budget || !budget->archive || budget->repeated_input || batches.size() < 2u)
        return;
    struct Key { uint32_t block = UINT32_MAX; uint32_t source = 0u; };
    std::array<Key, kGpuPaintHeightLocalityBatchWindow> order;
    using Blocks = std::unordered_set<uint32_t, std::hash<uint32_t>, std::equal_to<uint32_t>,
        SurfacePaintHostAllocator<uint32_t, SurfacePaintHostMemoryKind::Scratch>>;
    const auto previous_rejections = surface_paint_host_memory_thread_rejections();
    try {
        Blocks window_blocks, batch_blocks;
        const auto visit_blocks = [&](const auto& batch, const auto& visit) {
            const auto visit_root = [&](uint32_t facet) {
                const auto* root = budget->archive->root(facet);
                if (root && root->blocks)
                    for (uint32_t block : *root->blocks) visit(block);
            };
            for (const auto& root : batch.height_roots) visit_root(root.facet_id);
            for (const auto& root : batch.roots) visit_root(root.facet_id);
        };
        for (size_t begin = 0u; begin < batches.size(); begin += order.size()) {
            const uint32_t count = uint32_t(std::min(order.size(), batches.size() - begin));
            for (uint32_t i = 0u; i < count; ++i) {
                order[i] = {UINT32_MAX, i};
                visit_blocks(batches[begin + i], [&](uint32_t block) {
                    order[i].block = std::min(order[i].block, block);
                });
            }
            std::sort(order.begin(), order.begin() + count, [](const Key& a, const Key& b) {
                return a.block < b.block || (a.block == b.block && a.source < b.source);
            });
            uint32_t moved = 0u;
            for (uint32_t i = 0u; i < count; ++i) moved += order[i].source != i;
            if (moved == 0u) continue;
            const auto pin_windows = [&](bool reordered) {
                window_blocks.clear();
                uint32_t windows = 1u;
                for (uint32_t i = 0u; i < count; ++i) {
                    batch_blocks.clear();
                    visit_blocks(batches[begin + (reordered ? order[i].source : i)],
                        [&](uint32_t block) { batch_blocks.insert(block); });
                    size_t extra = 0u;
                    for (uint32_t block : batch_blocks) extra += window_blocks.count(block) == 0u;
                    if (window_blocks.size() + extra > budget->block_limit) {
                        ++windows;
                        window_blocks.clear();
                    }
                    window_blocks.insert(batch_blocks.begin(), batch_blocks.end());
                }
                return windows;
            };
            const uint32_t before = pin_windows(false);
            const uint32_t after = pin_windows(true);
            ++report.locality_windows;
            report.locality_pin_windows_before += before;
            report.locality_pin_windows_after += std::min(before, after);
            if (after >= before) continue;
            report.locality_reordered_batches += moved;
            // Apply destination->source cycles with one moved descriptor.
            // Root vectors are never copied or allocated during publication.
            for (uint32_t i = 0u; i < count; ++i) {
                if (order[i].source == i) continue;
                auto saved = std::move(batches[begin + i]);
                uint32_t destination = i;
                while (order[destination].source != i) {
                    const uint32_t source = order[destination].source;
                    batches[begin + destination] = std::move(batches[begin + source]);
                    order[destination].source = destination;
                    destination = source;
                }
                batches[begin + destination] = std::move(saved);
                order[destination].source = destination;
            }
        }
    } catch (const std::bad_alloc&) {
        // Optional scheduling must not reject already valid height input.
        // Completed cycles still contain the same exact independent roots.
        surface_paint_host_memory_thread_rejections() = previous_rejections;
        report.locality_scratch_rejected = true;
    }
}
} // namespace

bool gpu_paint_append_height_range_preview(
    GpuPaintHeightRangePreview& preview, double lower_z, double height, uint32_t target_state)
{
    const float lower = float(lower_z - kGpuPaintHeightRangeTolerance);
    const float upper = float(lower_z + height + kGpuPaintHeightRangeTolerance);
    if (!surface_paint_state_code_is_valid(target_state) ||
        !std::isfinite(lower_z) || !std::isfinite(height) || height <= 0. ||
        !std::isfinite(lower) || !std::isfinite(upper) || lower >= upper ||
        (!preview.bands.empty() && preview.target_state != target_state))
        return false;
    auto first = std::lower_bound(preview.bands.begin(), preview.bands.end(), lower,
        [](const auto& band, float z) { return band[1] < z; });
    if (first != preview.bands.end() && (*first)[0] <= lower && (*first)[1] >= upper)
        return true;
    float merged_lower = lower, merged_upper = upper;
    auto last = first;
    while (last != preview.bands.end() && (*last)[0] <= merged_upper) {
        merged_lower = std::min(merged_lower, (*last)[0]);
        merged_upper = std::max(merged_upper, (*last)[1]);
        ++last;
    }
    if (first == last) {
        preview.bands.insert(first, {merged_lower, merged_upper});
    } else {
        *first = {merged_lower, merged_upper};
        preview.bands.erase(first + 1, last);
    }
    preview.target_state = target_state;
    ++preview.revision;
    return true;
}

uint64_t gpu_paint_height_range_root_work_estimate(
    const GpuPaintSparseFixedPointRootGpuRecord& root,
    const GpuPaintSparseFixedPointContract& fp)
{
    if (!fp.valid() || fp.relation_dimensions != 3u || fp.inside_proof_enabled != 1u ||
        !gpu_paint_sparse_fixed_point_root_is_valid(root))
        return 0u;
    return height_root_work(root, fp.inside_radius_q, fp.outside_radius_q,
                            fp.precision_edge_limit_q, fp.max_lod);
}

static GpuPaintHeightWorkSlice plan_height_slice(
    const GpuPaintPersistentHierarchyWorkingWire& wire, uint32_t applied_segments,
    uint32_t root_limit, uint64_t work_limit, bool replay)
{
    GpuPaintHeightWorkSlice result;
    if (root_limit == 0u || work_limit == 0u || applied_segments >= wire.segments.size()) return result;
    const size_t end = size_t(applied_segments) +
        std::min<size_t>(root_limit, wire.segments.size() - applied_segments);
    for (size_t i = applied_segments; i < end; ++i) {
        const auto& descriptor = wire.segments[i];
        if (!height_descriptor_valid(descriptor) || (!replay && descriptor.root_count != 1u)) break;
        if (descriptor.root_count == 0u || descriptor.root_offset >= wire.roots.size() ||
            descriptor.root_count > wire.roots.size() - descriptor.root_offset ||
            (replay && descriptor.root_offset !=
                uint64_t(wire.segments[applied_segments].root_offset) + result.root_count)) return {};
        if (descriptor.root_count > root_limit - result.root_count) break;
        uint64_t work = 0u;
        for (uint32_t j = 0u; j < descriptor.root_count; ++j) {
            const auto& root = wire.roots[size_t(descriptor.root_offset) + j];
            if (!gpu_paint_sparse_fixed_point_root_is_valid(root)) return {};
            work += height_root_work(root, descriptor.inside_radius_q,
                descriptor.outside_radius_q, descriptor.precision_edge_limit_q, descriptor.max_lod);
        }
        // Only one indivisible singleton may exceed the work scheduling target.
        if (work > work_limit - result.estimated_work &&
            (result.segment_count != 0u || descriptor.root_count != 1u)) break;
        ++result.segment_count;
        result.root_count += descriptor.root_count;
        result.estimated_work += work;
        if (result.estimated_work >= work_limit || result.root_count == root_limit) break;
    }
    return result;
}

GpuPaintHeightWorkSlice gpu_paint_plan_height_replay_slice(
    const GpuPaintPersistentHierarchyWorkingWire& wire, uint32_t applied_segments,
    uint32_t root_limit, uint64_t work_limit)
{
    return plan_height_slice(wire, applied_segments, root_limit, work_limit, true);
}

GpuPaintHeightWorkSlice gpu_paint_plan_height_single_root_slice(
    const GpuPaintPersistentHierarchyWorkingWire& wire, uint32_t applied_segments,
    uint32_t root_limit, uint64_t work_limit)
{
    return plan_height_slice(wire, applied_segments, root_limit, work_limit, false);
}

bool gpu_paint_partition_height_range_segment(
    GpuPaintPersistentHierarchyWorkingSegment&& input,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& out_batches,
    uint32_t roots_per_batch, uint64_t work_per_batch,
    GpuPaintHeightRangeBatchReport* out_report,
    const GpuPaintHeightRangePageBudget* page_budget) try
{
    auto segment = std::move(input);
    if (out_report) *out_report = {};
    if (segment.operation != GpuPaintWorkingOperation::HeightRange ||
        roots_per_batch == 0u || work_per_batch == 0u ||
        (segment.height_roots.empty() && segment.roots.empty()) ||
        (!segment.height_roots.empty() && !segment.roots.empty()) ||
        (page_budget && page_budget->block_limit == 0u) ||
        (segment.height_roots.size() > kGpuPaintPersistentHierarchyWorkingMaxRoots) ||
        (segment.height_roots.empty() &&
         segment.roots.size() > kGpuPaintPersistentHierarchyWorkingMaxRoots) ||
        !segment.fixed_point.valid() || !segment.coverage.valid(segment.fixed_point))
        return false;

    // Height roots are sorted while they are still in their compact XYZ
    // representation. Each resulting batch is therefore already canonical by
    // facet id and the wire append path can avoid a second full batch copy.
    const bool compact_height = !segment.height_roots.empty();
    if (compact_height) {
        std::sort(segment.height_roots.begin(), segment.height_roots.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.facet_id < rhs.facet_id; });
    } else {
        std::sort(segment.roots.begin(), segment.roots.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.facet_id < rhs.facet_id; });
    }
    size_t root_count = compact_height ? segment.height_roots.size() : segment.roots.size();
    const auto root_at = [&](size_t index) {
        return compact_height ? segment.height_roots[index].expanded() : segment.roots[index];
    };

    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    batches.reserve((root_count - 1u) / roots_per_batch + 1u);
    GpuPaintHeightRangeBatchReport report;
    std::unordered_set<uint32_t> batch_blocks;
    HeightDependencyFacets uncertain_predecessor_facets, covered;
    const bool repeated = page_budget && page_budget->repeated_input;
    bool predecessor_proven = false;
    if (repeated) {
        const auto old_rejections = surface_paint_host_memory_thread_rejections();
        try {
            const auto* previous = page_budget->predecessor_wire;
            if (previous && page_budget->archive && previous->target_state == page_budget->merge_target)
                covered.resize((uint64_t(page_budget->archive->source_root_count) + 31u) / 32u, 0u);
            predecessor_proven = collect_height_dependency_growth_facets(
                previous, uncertain_predecessor_facets, covered);
        } catch (const std::bad_alloc&) {
            HeightDependencyFacets().swap(uncertain_predecessor_facets);
            surface_paint_host_memory_thread_rejections() = old_rejections;
            report.predecessor_proof_scratch_rejected = true;
        }
    }
    report.predecessor_proof_capacity_bytes =
        uint64_t(uncertain_predecessor_facets.capacity() + covered.capacity()) * sizeof(uint32_t);
    // Merge overlapping same-target intervals per facet. If any accepted
    // predicate covers the whole facet, its union with this sample is unchanged.
    // Keep the original boundary predicates, quantization, and append-only wire.
    if (predecessor_proven && !covered.empty()) {
        size_t kept = 0u;
        uint32_t previous_id = UINT32_MAX;
        for (size_t i = 0; i < root_count; ++i) {
            const auto root = root_at(i);
            if ((i && root.facet_id <= previous_id) || !gpu_paint_sparse_fixed_point_root_is_valid(root))
                return false;
            previous_id = root.facet_id;
            const bool inside = root.facet_id / 32u < covered.size() &&
                (covered[root.facet_id / 32u] & (1u << (root.facet_id % 32u))) != 0u;
            // A non-empty descriptor keeps the accepted sample serial and
            // frozen journal aligned even on a completely redundant revisit.
            if (inside && (kept != 0u || i + 1u < root_count)) continue;
            if (kept != i) {
                if (compact_height) segment.height_roots[kept] = segment.height_roots[i];
                else segment.roots[kept] = segment.roots[i];
            }
            ++kept;
        }
        report.elided_roots = uint32_t(root_count - kept);
        if (compact_height) segment.height_roots.resize(kept);
        else segment.roots.resize(kept);
        root_count = kept;
    }
    HeightDependencyFacets().swap(covered);
    report.root_count = uint32_t(root_count);
    size_t begin = 0u;
    uint64_t batch_work = 0u;
    bool batch_has_uncertain_root = false;
    bool batch_has_nonempty_peer = false;
    const auto flush = [&](size_t end) {
        GpuPaintPersistentHierarchyWorkingSegment batch;
        batch.operation = segment.operation;
        batch.fixed_point = segment.fixed_point;
        batch.coverage = segment.coverage;
        if (compact_height)
            batch.height_roots.assign(segment.height_roots.begin() + begin,
                                      segment.height_roots.begin() + end);
        else
            batch.roots.assign(segment.roots.begin() + begin, segment.roots.begin() + end);
        batches.emplace_back(std::move(batch));
        report.max_batch_work = std::max(report.max_batch_work, batch_work);
        report.max_batch_blocks = std::max(report.max_batch_blocks, static_cast<uint32_t>(batch_blocks.size()));
        if (batch_has_uncertain_root) {
            if (end - begin == 1u) {
                ++report.repeated_singleton_roots;
            } else {
                ++report.repeated_grouped_uncertain_roots;
                report.repeated_zero_dependency_grouped_roots += uint32_t(end - begin - 1u);
            }
        }
        batch_blocks.clear();
        batch_has_uncertain_root = false;
        batch_has_nonempty_peer = false;
        begin = end;
        batch_work = 0u;
    };
    for (size_t i = 0u; i < root_count; ++i) {
        const auto root = root_at(i);
        const uint64_t work = gpu_paint_height_range_root_work_estimate(root, segment.fixed_point);
        if (work == 0u || (i != 0u && root_at(i - 1u).facet_id == root.facet_id))
            return false;
        const auto* archived_root = page_budget && page_budget->archive ?
            page_budget->archive->root(root.facet_id) : nullptr;
        const auto* dependencies = archived_root && archived_root->blocks ? archived_root->blocks.get() : nullptr;
        if (page_budget && dependencies && dependencies->size() > page_budget->block_limit) {
            report.oversized_page_facet = root.facet_id;
            if (out_report) *out_report = report;
            return false; // No partial wire is appended on admission failure.
        }
        size_t extra_blocks = 0u;
        if (dependencies)
            for (uint32_t b : *dependencies) if (!batch_blocks.count(b)) ++extra_blocks;
        const bool uncertain = repeated && (!predecessor_proven ||
            std::binary_search(uncertain_predecessor_facets.begin(), uncertain_predecessor_facets.end(), root.facet_id));
        const bool empty_peer = repeated && predecessor_proven && !uncertain && page_budget->archive &&
            height_whole_root_proof(root, segment.fixed_point.inside_radius_q, segment.fixed_point.outside_radius_q) &&
            (!dependencies || dependencies->empty());
        // A growing root still has its original independently admissible pin
        // unit. Peers are whole-root for all predecessors and this sample with
        // no baseline dependencies. They cannot add blocks at a checkpoint;
        // a second growing root or any unproved peer must start a unit.
        const bool dependency_split = repeated && i != begin &&
            (uncertain ? batch_has_uncertain_root || batch_has_nonempty_peer :
                batch_has_uncertain_root && !empty_peer);
        const bool page_split = page_budget && i != begin &&
            (dependency_split || batch_blocks.size() + extra_blocks > page_budget->block_limit);
        if (i != begin && (i - begin >= roots_per_batch || batch_work >= work_per_batch ||
                          work > work_per_batch - batch_work || page_split)) {
            report.page_budget_splits += page_split ? 1u : 0u;
            report.repeated_dependency_splits += dependency_split ? 1u : 0u;
            flush(i);
        }
        if (dependencies) batch_blocks.insert(dependencies->begin(), dependencies->end());
        batch_has_uncertain_root = batch_has_uncertain_root || uncertain;
        batch_has_nonempty_peer = batch_has_nonempty_peer || (!uncertain && !empty_peer);
        report.repeated_uncertain_roots += uncertain ? 1u : 0u;
        report.repeated_proven_roots += repeated && !uncertain ? 1u : 0u;
        batch_work += work;
        report.total_estimated_work = work > std::numeric_limits<uint64_t>::max() - report.total_estimated_work ?
            std::numeric_limits<uint64_t>::max() : report.total_estimated_work + work;
        report.max_root_work = std::max(report.max_root_work, work);
        report.refined_root_count += work > 1u ? 1u : 0u;
        report.oversized_singleton_count += work > work_per_batch ? 1u : 0u;
    }
    flush(root_count);
    report.batch_count = uint32_t(batches.size());
    order_height_batches_by_page_locality(batches, page_budget, report);
    out_batches = std::move(batches);
    if (out_report != nullptr)
        *out_report = report;
    return true;
} catch (const std::bad_alloc&) {
    // Keep the accepted wire/output unchanged if private batch construction
    // cannot fit host memory. Do not publish a partially partitioned sample.
    return false;
}

bool gpu_paint_partition_height_range_segment(
    const GpuPaintPersistentHierarchyWorkingSegment& input,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& batches,
    uint32_t roots_per_batch, uint64_t work_per_batch,
    GpuPaintHeightRangeBatchReport* report, const GpuPaintHeightRangePageBudget* page_budget) try
{
    return gpu_paint_partition_height_range_segment(GpuPaintPersistentHierarchyWorkingSegment(input),
        batches, roots_per_batch, work_per_batch, report, page_budget);
} catch (const std::bad_alloc&) {
    if (report) *report = {};
    return false;
}

bool gpu_paint_partition_paged_brush_segment(
    GpuPaintPersistentHierarchyWorkingSegment segment,
    const GpuPaintWorkingPageArchive* archive,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& out_batches,
    GpuPaintPagedBrushBatchReport* out_report) try
{
    if (segment.operation != GpuPaintWorkingOperation::Brush)
        return false;
    // Validate root IDs and duplicates before splitting. Without an archive
    // snapshot, retain the proven singleton route.
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> validated;
    if (!gpu_paint_partition_working_segment_roots(
            std::move(segment), archive ? kGpuPaintPagedBrushRootsPerBatch : 1u,
            validated))
        return false;

    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    batches.reserve(validated.size());
    GpuPaintPagedBrushBatchReport report;
    for (const auto& group : validated) {
        GpuPaintPersistentHierarchyWorkingSegment batch;
        batch.operation = group.operation;
        batch.fixed_point = group.fixed_point;
        batch.coverage = group.coverage;
        std::unordered_set<uint32_t> blocks;
        const auto flush = [&]() {
            if (batch.roots.empty()) return;
            report.max_batch_roots = std::max(report.max_batch_roots,
                static_cast<uint32_t>(batch.roots.size()));
            report.max_baseline_blocks = std::max(report.max_baseline_blocks,
                static_cast<uint32_t>(blocks.size()));
            if (blocks.size() > kGpuPaintPagedBrushBaselineBlocksPerBatch)
                ++report.oversized_singletons;
            batches.emplace_back(std::move(batch));
            batch = {};
            batch.operation = group.operation;
            batch.fixed_point = group.fixed_point;
            batch.coverage = group.coverage;
            blocks.clear();
        };
        for (const auto& root : group.roots) {
            const auto* archived = archive ? archive->root(root.facet_id) : nullptr;
            const auto* dependencies = archived && archived->blocks ?
                archived->blocks.get() : nullptr;
            size_t extra = 0u;
            if (dependencies)
                for (const auto& dependency : *dependencies)
                    extra += blocks.count(dependency.block) == 0u;
            if (!batch.roots.empty() &&
                blocks.size() + extra > kGpuPaintPagedBrushBaselineBlocksPerBatch) {
                ++report.dependency_splits;
                flush();
            }
            batch.roots.push_back(root);
            if (dependencies)
                for (const auto& dependency : *dependencies)
                    blocks.insert(dependency.block);
        }
        flush();
    }
    report.batch_count = static_cast<uint32_t>(batches.size());
    out_batches = std::move(batches);
    if (out_report) *out_report = report;
    return true;
} catch (const std::bad_alloc&) {
    return false; // Preserve the previous output on a failed private build.
}

GpuPaintPersistentHierarchySegmentBuildStatus gpu_paint_build_height_range_segment(
    const TriangleMesh& mesh, const MeshChunkTree& tree,
    const SurfacePaintTransformMetric& metric,
    const GpuPaintStrokeBrushSample& sample, const PaintPrecisionContract& precision,
    GpuPaintPersistentHierarchyWorkingSegment& out_segment,
    GpuPaintPersistentHierarchySegmentBuildReport& report) try
{
    using Status = GpuPaintPersistentHierarchySegmentBuildStatus;
    report = {};
    auto fail = [&](Status status) { report.status = status; return status; };
    if (tree.empty() || tree.nodes().empty() || mesh.its.indices.empty() ||
        mesh.its.indices.size() > std::numeric_limits<uint32_t>::max())
        return fail(Status::InvalidMeshOrTopology);
    if (!surface_paint_precision_contract_is_valid(precision))
        return fail(Status::InvalidPrecisionContract);
    if (sample.cursor_type != TriangleSelector::HEIGHT_RANGE ||
        !sample.p0.allFinite() || !std::isfinite(sample.radius) || sample.radius <= 0.f)
        return fail(Status::InvalidSample);
    const Vec3d z_row = metric.local_to_world_linear.row(2).transpose();
    if (!metric.valid || !metric.local_to_world_linear.allFinite() || z_row.squaredNorm() == 0.)
        return fail(Status::InvalidTransform);
    const double centre = z_row.dot(sample.p0.cast<double>()) + sample.radius * 0.5;
    const double radius = sample.radius * 0.5 + kGpuPaintHeightRangeTolerance;
    // Match the CPU height edge cap while retaining finer cells for narrow bands.
    const double target = std::min(0.1, double(sample.radius) / precision.quality_divisor);
    const double guard = double(precision.max_lod) + 2.;
    const auto z_bounds = [&](const BoundingBoxf3& box) {
        const double mid = z_row.dot((box.min + box.max) * 0.5) - centre;
        const double extent = z_row.cwiseAbs().dot((box.max - box.min) * 0.5);
        return std::pair<double, double>(mid - extent, mid + extent);
    };
    const auto bounds = z_bounds(tree.mesh_bbox());
    const auto& box = tree.mesh_bbox();
    const Vec3d box_center = (box.min.cast<double>() + box.max.cast<double>()) * 0.5;
    const Vec3d half_extent = (box.max.cast<double>() - box.min.cast<double>()) * 0.5;
    const Vec3d world_extent = metric.local_to_world_linear.cwiseAbs() * half_extent;
    const double magnitude = std::max({std::abs(bounds.first), std::abs(bounds.second),
                                       world_extent.x(), world_extent.y(), radius, 1.});
    const double limit = double(kGpuPaintSparseFixedPointCoordinateLimit);
    // Power-of-two lattice; retain enough spare integer range for midpoint
    // error and coverage samples. Reject unrepresentable precision explicitly.
    const double required = std::max(magnitude / (limit - 64.), target / 4096.);
    const double quantum = std::exp2(std::ceil(std::log2(required)));
    if (!std::isfinite(centre) || !std::isfinite(quantum) || !(target > 0.) ||
        quantum <= 0. || target / quantum <= 2. * guard + 1.)
        return fail(Status::FixedPointContractFailed);
    GpuPaintPersistentHierarchyWorkingSegment segment;
    segment.operation = GpuPaintWorkingOperation::HeightRange;
    auto& fp = segment.fixed_point;
    fp.quantum_world = quantum;
    fp.relation_dimensions = 3u;
    fp.max_lod = precision.max_lod;
    fp.coordinate_error_q = uint32_t(guard);
    fp.inside_proof_enabled = 1u;
    fp.inside_radius_q = uint32_t(std::max(0., std::floor(radius / quantum - guard)));
    fp.outside_radius_q = uint32_t(std::ceil(radius / quantum + guard));
    fp.precision_edge_limit_q = uint32_t(std::floor(target / quantum - 2. * guard));
    segment.coverage.coverage_radius_q = uint32_t(std::round(radius / quantum));
    segment.coverage.categorical_threshold_u16 =
        surface_paint_quantize_coverage(precision.coverage_commit_threshold);
    if (!fp.valid() || !segment.coverage.valid(fp))
        return fail(Status::FixedPointContractFailed);
    report.source_facet_count = uint32_t(mesh.its.indices.size());
    report.target_cell_size_world = float(target);
    const double expanded = radius + guard * quantum;
    std::vector<int32_t> stack { 0 };
    while (!stack.empty()) {
        const int32_t index = stack.back();
        stack.pop_back();
        const auto& node = tree.nodes()[size_t(index)];
        const auto range = z_bounds(node.bbox_local);
        if (range.second < -expanded || range.first > expanded)
            continue;
        if (!node.is_leaf()) {
            if (node.left_child >= 0) stack.push_back(node.left_child);
            if (node.right_child >= 0) stack.push_back(node.right_child);
            continue;
        }
        for (uint32_t offset = 0; offset < node.chunk_count; ++offset) {
            const auto& chunk = tree.chunks()[node.chunk_begin + offset];
            for (int facet : chunk.facet_indices) {
                const auto& ids = mesh.its.indices[size_t(facet)];
                double z[3];
                for (int v = 0; v < 3; ++v) {
                    z[v] = z_row.dot(mesh.its.vertices[size_t(ids[v])].cast<double>()) - centre;
                    if (!std::isfinite(z[v]) || std::abs(z[v] / quantum) > limit)
                        return fail(Status::FixedPointContractFailed);
                }
                if (std::max({z[0], z[1], z[2]}) < -expanded ||
                    std::min({z[0], z[1], z[2]}) > expanded)
                    continue;
                if (segment.height_roots.size() >= kGpuPaintPersistentHierarchyWorkingMaxRoots)
                    return fail(Status::RootLimitExceeded);
                std::array<Vec3i32, 3> vertices;
                for (int v = 0; v < 3; ++v) {
                    Vec3d offset = metric.local_to_world_linear *
                        (mesh.its.vertices[size_t(ids[v])].cast<double>() - box_center);
                    offset.z() = z[v];
                    const Vec3d scaled = offset / quantum;
                    if (!scaled.allFinite() || scaled.cwiseAbs().maxCoeff() > limit)
                        return fail(Status::FixedPointContractFailed);
                    vertices[v] = scaled.array().round().cast<int32_t>();
                }
                GpuPaintPersistentHierarchyWorkingSegment::HeightRoot root{
                    uint32_t(facet), vertices[0].z(), vertices[1].z(), vertices[2].z(),
                    vertices[0].x(), vertices[0].y(), vertices[1].x(), vertices[1].y(),
                    vertices[2].x(), vertices[2].y()};
                if (!gpu_paint_sparse_fixed_point_root_is_valid(root.expanded()))
                    return fail(Status::FixedPointContractFailed);
                segment.height_roots.push_back(root);
            }
        }
    }
    if (segment.height_roots.empty())
        return fail(Status::EmptyReachability);
    report.reached_facet_count = report.fixed_root_count = uint32_t(segment.height_roots.size());
    out_segment = std::move(segment);
    return fail(Status::Success);
} catch (const std::bad_alloc&) {
    return report.status = GpuPaintPersistentHierarchySegmentBuildStatus::HostAllocationFailed;
}
} // namespace Slic3r::GUI
