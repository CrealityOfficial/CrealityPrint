#ifndef slic3r_GUI_GpuPaintRegionEdit_hpp_
#define slic3r_GUI_GpuPaintRegionEdit_hpp_
#include "../Working/PersistentHierarchyWorking.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHierarchy.hpp"
#include <memory>
#include <functional>
#include <optional>

namespace Slic3r::GUI {
// Tool intent and execution predicate are separate. Every kind is one queued
// operation / one history entry; a renderer snapshot is never its authority.
enum class GpuPaintOperationKind : uint8_t { Brush = 0, Fill = 1, GapFill = 2, ClearAll = 3, Triangle = 4 };
struct GpuPaintRegionCell {
    SurfacePaintCellKey key;
    uint32_t target = 0;
};
// An immutable input may share the already computed exact membership. Reading
// a cell must not allocate or depend on a hover lease or query-local handles.
struct GpuPaintRegionCellSource {
    virtual ~GpuPaintRegionCellSource() = default;
    virtual size_t size() const noexcept = 0;
    virtual GpuPaintRegionCell at(size_t index) const = 0;
    virtual uint64_t retained_bytes() const noexcept = 0;
    // Immutable window providers cache this diagnostic digest, not authority.
    virtual std::optional<uint64_t> cached_content_hash() const noexcept { return {}; }
};
struct GpuPaintRegionEdit {
    SurfacePaintRevision base_revision;
    // Set only after the complete immutable provider passes key/order checks.
    // Windowing must never accept just a valid prefix of malformed input.
    uint32_t validated_source_facets = 0u;
    std::vector<GpuPaintRegionCell> cells;
    std::shared_ptr<const GpuPaintRegionCellSource> member_source;
    size_t cell_count() const noexcept { return member_source ? member_source->size() : cells.size(); }
    bool empty() const noexcept { return cell_count() == 0u; }
    GpuPaintRegionCell cell_at(size_t index) const { return member_source ? member_source->at(index) : cells.at(index); }
};
inline void gpu_paint_region_hash_cell(uint64_t& hash, const GpuPaintRegionCell& cell)
{
    for (uint32_t value : {cell.key.facet_id, uint32_t(cell.key.level),
            uint32_t(cell.key.child_path), uint32_t(cell.key.child_path >> 32u), cell.target})
        for (unsigned shift = 0; shift < 32; shift += 8) {
            hash ^= uint8_t(value >> shift); hash *= 1099511628211ull;
        }
}
inline uint64_t gpu_paint_region_content_hash(const GpuPaintRegionEdit& edit)
{
    if (edit.member_source)
        if (const auto cached = edit.member_source->cached_content_hash()) return *cached;
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < edit.cell_count(); ++i) gpu_paint_region_hash_cell(hash, edit.cell_at(i));
    return hash;
}
// Owns a view of exact members only. No expanded roots, query graph or copied keys.
// Returns null for a nonvalidated source, invalid offset or memory admission failure.
std::shared_ptr<const GpuPaintRegionEdit> gpu_paint_region_execution_window(
    std::shared_ptr<const GpuPaintRegionEdit> source, size_t offset);
// Region roots encode logical keys as 16-bit limbs in the existing 64-byte
// root transport, not positions. ABI 15 packs at most this many non-overlapping
// cells of one source facet into a Morton-ordered span. cx=0 is a singleton or
// member; cx>=2 is the head's span length. Per-cell bz keeps gap multi-color.
inline constexpr uint32_t kGpuPaintRegionCellsPerSpan = 4096u;
// Logical selection capacity is independent of the bounded GPU Working wire.
inline constexpr size_t kGpuPaintRegionMaxSelectedCells = 50'000'000u;
inline constexpr size_t kGpuPaintRegionWindowCells = 262'144u;
inline constexpr size_t kGpuPaintRegionWindowSpans = 1024u;
struct GpuPaintRegionInterval { uint32_t lo = 0u; uint32_t hi = 0u; };

// Reverse the sixteen two-bit child groups into a normalized depth-16 address.
// A shallower cell owns the inclusive interval of all its depth-16 descendants.
inline uint32_t gpu_paint_region_morton_lo(uint32_t path)
{
    path = (path << 16u) | (path >> 16u);
    path = ((path & 0x00ff00ffu) << 8u) | ((path & 0xff00ff00u) >> 8u);
    path = ((path & 0x0f0f0f0fu) << 4u) | ((path & 0xf0f0f0f0u) >> 4u);
    return ((path & 0x33333333u) << 2u) | ((path & 0xccccccccu) >> 2u);
}
inline bool gpu_paint_region_key_interval(const SurfacePaintCellKey& key,
    GpuPaintRegionInterval& out)
{
    if (!surface_paint_cell_key_is_valid(key)) return false;
    const uint32_t lo = gpu_paint_region_morton_lo(uint32_t(key.child_path));
    const uint32_t suffix = key.level == 0u ? UINT32_MAX :
        key.level == kSurfacePaintMaxLevel ? 0u :
        (uint32_t(1u) << (32u - 2u * key.level)) - 1u;
    out = {lo, lo | suffix};
    return true;
}
inline uint32_t gpu_paint_region_span_count(const GpuPaintSparseFixedPointRootGpuRecord& r)
{
    return r.cx == 0 ? 1u : r.cx >= 2 && uint32_t(r.cx) <= kGpuPaintRegionCellsPerSpan ?
        uint32_t(r.cx) : 0u;
}
inline bool gpu_paint_region_root_interval(const GpuPaintSparseFixedPointRootGpuRecord& r,
    GpuPaintRegionInterval& out)
{
    if (r.ax < 0 || r.ax > 65535 || r.ay < 0 || r.ay > 65535 ||
        r.az < 0 || r.az > 65535 || r.bx < 0 || r.bx > 65535 ||
        r.by < 0 || r.by > kSurfacePaintMaxLevel) return false;
    SurfacePaintCellKey key;
    key.facet_id = r.facet_id; key.level = uint16_t(r.by);
    key.child_path = uint64_t(r.ax) | (uint64_t(r.ay) << 16u) |
        (uint64_t(r.az) << 32u) | (uint64_t(r.bx) << 48u);
    return gpu_paint_region_key_interval(key, out);
}
inline bool gpu_paint_region_root_valid(const GpuPaintSparseFixedPointRootGpuRecord& r)
{
    GpuPaintRegionInterval interval;
    return gpu_paint_sparse_fixed_point_root_is_valid(r) && r.clip_enabled == 0u && r.bz >= 0 &&
        surface_paint_state_code_is_valid(uint32_t(r.bz)) &&
        gpu_paint_region_span_count(r) != 0u && r.cy == 0 && r.cz == 0 &&
        gpu_paint_region_root_interval(r, interval);
}
inline bool gpu_paint_region_span_valid(const GpuPaintSparseFixedPointRootGpuRecord* roots,
    size_t root_count, size_t head_offset, uint32_t& out_count)
{
    out_count = 0u;
    if (roots == nullptr || head_offset >= root_count ||
        !gpu_paint_region_root_valid(roots[head_offset])) return false;
    const auto& head = roots[head_offset];
    const uint32_t count = gpu_paint_region_span_count(head);
    if (count > root_count - head_offset) return false;
    GpuPaintRegionInterval previous;
    if (!gpu_paint_region_root_interval(head, previous)) return false;
    for (uint32_t i = 1u; i < count; ++i) {
        const auto& member = roots[head_offset + i];
        GpuPaintRegionInterval interval;
        if (!gpu_paint_region_root_valid(member) || member.cx != 0 ||
            member.facet_id != head.facet_id ||
            !gpu_paint_region_root_interval(member, interval) || previous.hi >= interval.lo)
            return false;
        previous = interval;
    }
    out_count = count;
    return true;
}
// Each descriptor owns one bounded source-facet span. roots_per_batch remains
// a positive unique-facet budget; a single span satisfies even the paged value 1.
// All descriptors still belong to one input, Page transaction, and undo entry.
bool gpu_paint_build_region_segments(const GpuPaintRegionEdit& edit, size_t facet_count,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& out, size_t roots_per_batch = 1024u);
// Validate the complete input before the first callback, then materialize only
// one span at a time. A false callback aborts the private operation; callers must
// not publish its prefix. The callback must not retain expanded staging roots.
bool gpu_paint_visit_region_segments(const GpuPaintRegionEdit& edit, size_t facet_count,
    const std::function<bool(GpuPaintPersistentHierarchyWorkingSegment&&)>& consume);
} // namespace Slic3r::GUI
#endif
