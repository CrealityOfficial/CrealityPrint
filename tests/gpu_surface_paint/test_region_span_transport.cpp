#include "slic3r/GUI/GpuSurfacePaint/Operations/RegionEdit.hpp"
#include "RegressionMetrics.hpp"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace {
// This independent contract also lets --legacy-producer-red link the old
// production library. It deliberately references no newly added symbol.
constexpr uint32_t packet_cells = 4096u;
using Segment = GpuPaintPersistentHierarchyWorkingSegment;
using Wire = GpuPaintPersistentHierarchyWorkingWire;
using BuildStatus = GpuPaintPersistentHierarchyWorkingStatus;
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }

GpuPaintRegionEdit dense_edit(size_t count, uint32_t facet = 0u, uint16_t level = 12u)
{
    GpuPaintRegionEdit edit;
    edit.cells.reserve(count);
    for (size_t i = 0u; i < count; ++i) {
        SurfacePaintCellKey key = surface_paint_root_cell_key(facet);
        key.level = level; key.child_path = uint64_t(i);
        edit.cells.push_back({key, 3u});
    }
    return edit;
}

uint64_t wire_bytes(const Wire& wire)
{
    return uint64_t(wire.segments.size()) * sizeof(wire.segments.front()) +
        uint64_t(wire.roots.size()) * sizeof(wire.roots.front());
}

uint64_t key_interval_low(const GpuPaintSparseFixedPointRootGpuRecord& root)
{
    const uint64_t path = uint64_t(uint32_t(root.ax)) | (uint64_t(uint32_t(root.ay)) << 16u) |
        (uint64_t(uint32_t(root.az)) << 32u) | (uint64_t(uint32_t(root.bx)) << 48u);
    uint64_t result = 0u;
    for (uint32_t i = 0u; i < uint32_t(root.by); ++i)
        result |= ((path >> (i * 2u)) & 3u) << (30u - i * 2u);
    return result;
}

void validate_packets(const std::vector<Segment>& segments, size_t expected_cells)
{
    size_t count = 0u;
    uint32_t last_facet = 0u;
    uint64_t last_high = 0u;
    bool first = true;
    for (const auto& segment : segments) {
        require(segment.operation == GpuPaintWorkingOperation::RegionCells &&
            !segment.roots.empty() && segment.roots.size() <= packet_cells,
            "Region packet must be bounded and typed");
        const auto& head = segment.roots.front();
        require(head.cx == (segment.roots.size() == 1u ? 0 : int32_t(segment.roots.size())),
            "Region packet head must encode the complete indivisible span");
        for (size_t i = 0u; i < segment.roots.size(); ++i) {
            const auto& root = segment.roots[i];
            require(root.facet_id == head.facet_id && root.cy == 0 && root.cz == 0 &&
                (i == 0u || root.cx == 0), "Region members must retain one facet and zero span marker");
            const uint64_t low = key_interval_low(root);
            const uint64_t width = uint64_t(1) << (32u - uint32_t(root.by) * 2u);
            require(first || root.facet_id > last_facet ||
                (root.facet_id == last_facet && last_high < low),
                "Region Morton intervals must be sorted, unique and prefix free across packets");
            first = false; last_facet = root.facet_id; last_high = low + width - 1u;
            ++count;
        }
    }
    require(count == expected_cells, "Region packing lost a selected cell");
}

void descriptor_gate()
{
    constexpr size_t cells = 16'384u;
    auto edit = dense_edit(cells);
    std::vector<Segment> segments;
    require(gpu_paint_build_region_segments(edit, 1u, segments, 1u), "legacy producer input must be accepted");
    std::cout << "RegionProducerGate selected_cells=" << cells << " descriptor_count=" << segments.size()
        << " descriptor_bound=" << (cells + packet_cells - 1u) / packet_cells << '\n';
    require(segments.size() <= (cells + packet_cells - 1u) / packet_cells,
        "LEGACY_REGION_DESCRIPTOR_EXPANSION_RED: one-key descriptors exceed bounded packet work");
}

void large_producer(GpuPaintTest::CaseMetrics& metrics)
{
    constexpr size_t cells = 2'360'000u;
    metrics.sample("before_2360000_selected_cells");
    auto edit = dense_edit(cells);
    std::reverse(edit.cells.begin(), edit.cells.end()); // producer must establish interval order itself.
    metrics.sample("selection_input_allocated");
    std::vector<Segment> segments;
    require(gpu_paint_build_region_segments(edit, 1u, segments, 1u), "large exact selection producer");
    validate_packets(segments, cells);
    require(segments.size() == (cells + packet_cells - 1u) / packet_cells,
        "2.36M cells must use ceil(K/4096) descriptors");
    metrics.sample("bounded_packets_built");
    Wire wire;
    GpuPaintPersistentHierarchyWorkingReport report;
    require(gpu_paint_build_persistent_hierarchy_working_wire(segments, 3u, wire, report) == BuildStatus::Success,
        "large span wire admission must remain within the existing 4M-root ceiling");
    const uint64_t old_payload = uint64_t(cells) *
        (sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord) + sizeof(GpuPaintSparseFixedPointRootGpuRecord));
    // ABI 17 roots are 64 bytes (formerly 48). Verify exact descriptor
    // savings instead of a percentage tied to the old root layout.
    const uint64_t expected_payload = uint64_t(cells) * sizeof(GpuPaintSparseFixedPointRootGpuRecord) +
        uint64_t(segments.size()) * sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord);
    const uint64_t descriptor_savings = uint64_t(cells - segments.size()) *
        sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord);
    require(wire.roots.size() == cells && wire.segments.size() == segments.size() &&
        wire.initial_frontier_count() == 1u && wire_bytes(wire) == expected_payload &&
        old_payload - wire_bytes(wire) == descriptor_savings,
        "Region transport must retain every root and remove exactly the redundant descriptors");
    std::cout << "RegionProducerPressure selected_cells=" << cells << " descriptors=" << segments.size()
        << " packet_limit=" << packet_cells << " payload_bytes=" << wire_bytes(wire)
        << " legacy_singleton_payload_bytes=" << old_payload << " root_limit="
        << kGpuPaintPersistentHierarchyWorkingMaxRoots << '\n';
    metrics.sample("large_wire_admitted");
}

void prefix_free_and_transactional()
{
    auto edit = dense_edit(8193u, 1u);
    // A distinct facet at multiple depths includes the level-16 interval end.
    SurfacePaintCellKey root = surface_paint_root_cell_key(0u), child;
    require(surface_paint_child_cell_key(root, SurfacePaintChild(1u), child), "coarse test child");
    edit.cells.push_back({child, 2u});
    auto deep = root; deep.level = 16u; deep.child_path = 0xffffffffull;
    edit.cells.push_back({deep, 4u});
    std::reverse(edit.cells.begin(), edit.cells.end());
    std::vector<Segment> segments;
    require(gpu_paint_build_region_segments(edit, 2u, segments, 1u), "mixed-depth disjoint packet build");
    validate_packets(segments, edit.cells.size());
    require(segments.size() == 4u, "packet chunks must not merge distinct source facets");
    const size_t accepted = segments.size();
    Wire packed;
    GpuPaintPersistentHierarchyWorkingReport packed_report;
    require(gpu_paint_build_persistent_hierarchy_working_wire(segments, 3u, packed, packed_report) == BuildStatus::Success,
        "mixed-depth multi-facet span wire");
    GpuPaintPersistentHierarchyWorkingHistoryIndex index;
    require(gpu_paint_build_persistent_hierarchy_working_history_index(packed, 2u, index, packed_report) == BuildStatus::Success &&
        index.facet_segment_offsets == std::vector<uint32_t>({0u, 1u, 4u}) &&
        index.facet_segment_indices == std::vector<uint32_t>({0u, 1u, 2u, 3u}) &&
        packed_report.root_record_count == edit.cells.size(),
        "CSR history must index each packed span head once, including three chunks of one facet, while reporting all payload roots");
    const auto accepted_index = index;
    auto truncated = packed;
    ++truncated.roots.front().cx;
    require(gpu_paint_build_persistent_hierarchy_working_history_index(truncated, 2u, index, packed_report) != BuildStatus::Success &&
        index.facet_segment_offsets == accepted_index.facet_segment_offsets &&
        index.facet_segment_indices == accepted_index.facet_segment_indices,
        "truncated span history rejection must preserve the accepted CSR index");
    edit.cells.push_back(edit.cells.front());
    require(!gpu_paint_build_region_segments(edit, 2u, segments, 1u) && segments.size() == accepted,
        "duplicate rejection must preserve the accepted packet output");
    edit.cells.pop_back(); edit.cells.push_back({root, 2u});
    require(!gpu_paint_build_region_segments(edit, 2u, segments, 1u) && segments.size() == accepted,
        "ancestor overlap rejection must be atomic regardless of input/depth order");
    edit.cells.pop_back(); edit.cells.front().key.facet_id = 2u;
    require(!gpu_paint_build_region_segments(edit, 2u, segments, 1u) && segments.size() == accepted,
        "out-of-source facet must reject atomically");
    class OversizeMembers final : public GpuPaintRegionCellSource {
    public:
        size_t size() const noexcept override { return size_t(kGpuPaintRegionMaxSelectedCells) + 1u; }
        GpuPaintRegionCell at(size_t) const override { throw std::runtime_error("oversize input must reject before reading members"); }
        uint64_t retained_bytes() const noexcept override { return sizeof(*this); }
    };
    edit = {};
    edit.member_source = std::make_shared<OversizeMembers>();
    require(!gpu_paint_build_region_segments(edit, 1u, segments, 1u) && segments.size() == accepted,
        "the 50M selection ceiling must reject atomically before allocating execution data");
}

void append_and_partition_validation()
{
    std::vector<Segment> segments;
    require(gpu_paint_build_region_segments(dense_edit(17u), 1u, segments, 1u) && segments.size() == 1u,
        "atomic span validation fixture");
    Wire wire; GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport report;
    require(gpu_paint_append_persistent_hierarchy_working_wire(segments.front(), 3u, 1u, wire, append, report) ==
        BuildStatus::Success, "valid span append");
    const auto accepted_roots = wire.roots; const auto accepted_descriptors = wire.segments;
    const auto accepted_hash = wire.prefix_payload_hashes; const auto accepted_append = append;
    const auto accepted_frontier = wire.initial_frontier; const auto accepted_height = wire.initial_height_facets;
    const auto accepted_abi = wire.abi_version, accepted_target = wire.target_state;
    const auto reject = [&](Segment malformed) {
        require(gpu_paint_append_persistent_hierarchy_working_wire(malformed, 3u, 1u, wire, append, report) !=
            BuildStatus::Success, "malformed span must be rejected by actual wire admission");
        require(wire.roots.size() == accepted_roots.size() && wire.segments.size() == accepted_descriptors.size() &&
            std::memcmp(wire.roots.data(), accepted_roots.data(), wire.roots.size() * sizeof(wire.roots.front())) == 0 &&
            std::memcmp(wire.segments.data(), accepted_descriptors.data(), wire.segments.size() * sizeof(wire.segments.front())) == 0 &&
            wire.prefix_payload_hashes == accepted_hash && wire.abi_version == accepted_abi && wire.target_state == accepted_target &&
            wire.initial_height_facets == accepted_height && wire.initial_frontier.size() == accepted_frontier.size() &&
            std::memcmp(wire.initial_frontier.data(), accepted_frontier.data(),
                wire.initial_frontier.size() * sizeof(wire.initial_frontier.front())) == 0 &&
            append.frontier_visit_epochs == accepted_append.frontier_visit_epochs &&
            append.source_facet_count == accepted_append.source_facet_count && append.frontier_epoch == accepted_append.frontier_epoch &&
            append.target_state == accepted_append.target_state && append.coverage_pattern_version == accepted_append.coverage_pattern_version &&
            append.coverage_sample_count == accepted_append.coverage_sample_count &&
            append.coverage_threshold_u16 == accepted_append.coverage_threshold_u16 && append.max_lod == accepted_append.max_lod &&
            append.initialized == accepted_append.initialized,
            "rejected span must preserve the complete accepted wire, frontier, hashes and append contract/bookkeeping");
    };
    for (int32_t count : {-1, 1, 18, 4097}) { auto bad = segments.front(); bad.roots.front().cx = count; reject(std::move(bad)); }
    auto bad = segments.front(); bad.roots[1].cx = 2; reject(std::move(bad));
    bad = segments.front(); bad.roots[1].facet_id = 1u; reject(std::move(bad));
    bad = segments.front(); std::swap(bad.roots[1], bad.roots[2]); reject(std::move(bad));
    bad = segments.front(); bad.roots[2] = bad.roots[1]; reject(std::move(bad));
    bad = segments.front(); bad.roots[1].by = 0; bad.roots[1].ax = bad.roots[1].ay = 0; reject(std::move(bad));
    std::vector<Segment> partitions;
    require(gpu_paint_partition_working_segment_roots(segments.front(), 1u, partitions) && partitions.size() == 1u &&
        partitions.front().roots.size() == 17u && partitions.front().roots.front().cx == 17,
        "generic root partitioning must preserve an indivisible Region span even at root batch one");
    // Two individually valid span heads in descending facet order must not
    // be silently sorted through their members or accepted as a valid packet.
    std::vector<Segment> second_facet;
    require(gpu_paint_build_region_segments(dense_edit(2u, 1u), 2u, second_facet, 1u), "second legal facet span");
    Segment descending = second_facet.front();
    descending.roots.insert(descending.roots.end(), segments.front().roots.begin(), segments.front().roots.end());
    auto unchanged = wire;
    require(gpu_paint_build_persistent_hierarchy_working_wire({descending}, 3u, unchanged, report) == BuildStatus::InvalidRoot &&
        unchanged.roots.size() == wire.roots.size() && unchanged.segments.size() == wire.segments.size() &&
        unchanged.prefix_payload_hashes == wire.prefix_payload_hashes,
        "descending legal facet span heads must reject atomically before canonicalization can shuffle members");
    // The one-cell legacy representation remains an accepted typed packet.
    require(gpu_paint_build_region_segments(dense_edit(1u), 1u, segments, 1u) && segments.front().roots.front().cx == 0 &&
        gpu_paint_append_persistent_hierarchy_working_wire(segments.front(), 3u, 1u, wire, append, report) == BuildStatus::Success,
        "legacy singleton compatibility must be retained");
}
} // namespace

int main(int argc, char** argv)
{
    bool legacy_red = false; std::string output;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--legacy-producer-red") legacy_red = true;
        else if (arg == "--metrics" && i + 1 < argc) output = argv[++i];
        else { std::cerr << "unknown argument: " << arg << '\n'; return 2; }
    }
    GpuPaintTest::RegressionMetrics metrics("region_span_transport", "real CPU producer and wire admission; process memory, no physical VRAM");
    metrics.run("bounded_descriptor_gate", [](auto&) { descriptor_gate(); });
    // A quick old-library RED never allocates the multi-million singleton path.
    if (metrics.passed() && !legacy_red) {
        metrics.run("prefix_free_mixed_depth_and_existing_limit", [](auto&) { prefix_free_and_transactional(); });
        metrics.run("atomic_span_append_and_indivisible_partition", [](auto&) { append_and_partition_validation(); });
        metrics.run("2360000_cell_producer_payload_and_memory", [](auto& sample) { large_producer(sample); });
    }
    if (!output.empty()) metrics.write(output);
    return metrics.passed() ? 0 : 1;
}
