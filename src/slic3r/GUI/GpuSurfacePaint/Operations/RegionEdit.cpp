#include "RegionEdit.hpp"
#include <algorithm>
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
namespace Slic3r::GUI {
namespace {
class RegionWindow final : public GpuPaintRegionCellSource {
    static constexpr size_t control_bytes = 512u;
    std::shared_ptr<const GpuPaintRegionEdit> m_source;
    size_t m_begin, m_count;
    uint64_t m_hash;
    SurfacePaintHostMemoryScope* m_scope;
public:
    RegionWindow(std::shared_ptr<const GpuPaintRegionEdit> source, size_t begin, size_t count, uint64_t hash)
        : m_source(std::move(source)), m_begin(begin), m_count(count), m_hash(hash), m_scope(surface_paint_host_memory_scope()) {
        surface_paint_host_memory().acquire(control_bytes, SurfacePaintHostMemoryKind::Scratch);
    }
    ~RegionWindow() override {
        auto*& current = surface_paint_host_memory_scope();
        auto* previous = current;
        if (current != m_scope) current = nullptr;
        surface_paint_host_memory().release(control_bytes, SurfacePaintHostMemoryKind::Scratch);
        current = previous;
    }
    size_t size() const noexcept override { return m_count; }
    GpuPaintRegionCell at(size_t i) const override {
        if (i >= m_count) throw std::out_of_range("region window member");
        return m_source->cell_at(m_begin + i);
    }
    uint64_t retained_bytes() const noexcept override { return control_bytes + m_source->member_source->retained_bytes(); }
    std::optional<uint64_t> cached_content_hash() const noexcept override { return m_hash; }
};
}
std::shared_ptr<const GpuPaintRegionEdit> gpu_paint_region_execution_window(
    std::shared_ptr<const GpuPaintRegionEdit> source, size_t offset)
{
    if (!source || !source->validated_source_facets || !source->member_source ||
        !source->cells.empty() || source->cell_count() > kGpuPaintRegionMaxSelectedCells ||
        offset >= source->cell_count()) return {};
    try {
        size_t end = offset, spans = 0u, span_cells = 0u;
        uint32_t facet = UINT32_MAX;
        uint64_t hash = 1469598103934665603ull;
        while (end < source->cell_count() && end - offset < kGpuPaintRegionWindowCells) {
            const auto cell = source->cell_at(end);
            if (cell.key.facet_id != facet || span_cells == kGpuPaintRegionCellsPerSpan) {
                if (spans == kGpuPaintRegionWindowSpans) break;
                ++spans; span_cells = 0u; facet = cell.key.facet_id;
            }
            gpu_paint_region_hash_cell(hash, cell); ++end; ++span_cells;
        }
        auto window = std::make_shared<GpuPaintRegionEdit>();
        window->base_revision = source->base_revision;
        window->validated_source_facets = source->validated_source_facets;
        window->member_source = std::make_shared<RegionWindow>(std::move(source), offset, end-offset, hash);
        return window;
    } catch (const std::bad_alloc&) { return {}; }
}
bool gpu_paint_visit_region_segments(const GpuPaintRegionEdit& edit, size_t facet_count,
    const std::function<bool(GpuPaintPersistentHierarchyWorkingSegment&&)>& consume)
{
    if (!consume || edit.empty() || edit.cell_count() > kGpuPaintRegionMaxSelectedCells ||
        (edit.member_source && !edit.cells.empty())) return false;
    try {
        std::vector<GpuPaintRegionCell> cells;
        if (!edit.member_source) {
            cells = edit.cells;
            std::sort(cells.begin(), cells.end(), [](const auto& a, const auto& b) {
                return a.key.facet_id != b.key.facet_id ? a.key.facet_id < b.key.facet_id :
                    gpu_paint_region_morton_lo(uint32_t(a.key.child_path)) <
                    gpu_paint_region_morton_lo(uint32_t(b.key.child_path));
            });
        }
        const auto at = [&](size_t i) { return edit.member_source ? edit.cell_at(i) : cells[i]; };
        // Inclusive dyadic intervals are either disjoint or ancestral. Adjacent
        // intervals therefore prove the complete prefix-free grammar in O(K),
        // without a map node or an ancestor walk for every selected cell.
        GpuPaintRegionInterval previous;
        uint32_t previous_facet = UINT32_MAX;
        // Validate all immutable input before the first private wire append.
        for (size_t i = 0; i < edit.cell_count(); ++i) {
            const auto cell = at(i);
            GpuPaintRegionInterval interval;
            if (cell.key.facet_id >= facet_count || !surface_paint_state_code_is_valid(cell.target) ||
                !gpu_paint_region_key_interval(cell.key, interval) ||
                (i && (cell.key.facet_id < previous_facet ||
                    (cell.key.facet_id == previous_facet && previous.hi >= interval.lo)))) return false;
            previous_facet = cell.key.facet_id; previous = interval;
        }
        for (size_t begin = 0u; begin < edit.cell_count();) {
            const auto first = at(begin);
            size_t end = begin + 1u;
            while (end < edit.cell_count() && end - begin < kGpuPaintRegionCellsPerSpan &&
                   at(end).key.facet_id == first.key.facet_id) ++end;
            struct StagingCharge {
                uint64_t bytes;
                explicit StagingCharge(size_t count):bytes(count*sizeof(GpuPaintSparseFixedPointRootGpuRecord)+32u) {
                    surface_paint_host_memory().acquire(size_t(bytes),SurfacePaintHostMemoryKind::Scratch);
                }
                ~StagingCharge(){surface_paint_host_memory().release(size_t(bytes),SurfacePaintHostMemoryKind::Scratch);}
            } charge(end-begin);
            GpuPaintPersistentHierarchyWorkingSegment segment;
            segment.operation = GpuPaintWorkingOperation::RegionCells;
            segment.fixed_point.quantum_world = 1.;
            segment.fixed_point.relation_dimensions = 3;
            segment.fixed_point.precision_edge_limit_q = 1;
            segment.fixed_point.max_lod = kSurfacePaintMaxLevel;
            segment.fixed_point.coordinate_error_q = kSurfacePaintMaxLevel + 2;
            segment.coverage.coverage_radius_q = 1;
            segment.roots.reserve(end - begin);
            if(segment.roots.capacity()>end-begin)return false;
            for (size_t i = begin; i < end; ++i) {
                const auto cell = at(i);
                GpuPaintSparseFixedPointRootGpuRecord root;
                root.facet_id = cell.key.facet_id;
                root.ax = int32_t(cell.key.child_path & 65535u);
                root.ay = int32_t((cell.key.child_path >> 16u) & 65535u);
                root.az = int32_t((cell.key.child_path >> 32u) & 65535u);
                root.bx = int32_t((cell.key.child_path >> 48u) & 65535u);
                root.by = cell.key.level; root.bz = int32_t(cell.target);
                if (i == begin && end - begin >= 2u) root.cx = int32_t(end - begin);
                segment.roots.push_back(root);
            }
            if (!consume(std::move(segment))) return false;
            begin = end;
        }
        // One descriptor owns one facet span. Generic root partitioning would
        // split its members, so the bounded span is the atomic scheduling unit.
        return true;
    } catch (const std::bad_alloc&) { return false; }
}
bool gpu_paint_build_region_segments(const GpuPaintRegionEdit& edit, size_t facet_count,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& out, size_t roots_per_batch)
{
    if (!roots_per_batch) return false;
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
    if (!gpu_paint_visit_region_segments(edit, facet_count, [&](auto&& segment) {
        segments.push_back(std::move(segment)); return true;
    })) return false;
    out = std::move(segments); return true;
}
} // namespace Slic3r::GUI
