#include "PersistentHierarchyWorking.hpp"
#include "../Operations/RegionEdit.hpp"
#include "../Operations/HeightRange.hpp"
#include "../Archive/WorkingPageArchive.hpp"

#include "libslic3r/SurfacePaint/SurfacePaintTypes.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <set>
#include <string>
#include <utility>

namespace Slic3r::GUI {
namespace {

bool checked_add(uint64_t value, uint64_t& total)
{
    if (value > std::numeric_limits<uint64_t>::max() - total)
        return false;
    total += value;
    return true;
}

bool checked_bytes(size_t count, size_t stride, uint64_t& total)
{
    if (stride != 0u && count > std::numeric_limits<uint64_t>::max() / stride)
        return false;
    return checked_add(static_cast<uint64_t>(count) * stride, total);
}

uint32_t coverage_error_bound(uint32_t sample_count)
{
    if (sample_count == kGpuPaintSparseCoverageSampleCount4)
        return 32768u;
    if (sample_count == kGpuPaintSparseCoverageSampleCount16)
        return 16384u;
    return 0u;
}

bool valid_target_state(uint32_t state)
{
    return surface_paint_state_code_is_valid(state);
}

bool valid_segment_root_storage(const GpuPaintPersistentHierarchyWorkingSegment& segment)
{
    return segment.height_roots.empty() ||
        (segment.operation == GpuPaintWorkingOperation::HeightRange && segment.roots.empty());
}

// Canonicalize compact inputs without allocating expanded GPU records. The
// only 64-byte copy of a height payload is written to the authoritative wire.
class CanonicalSegmentRoots {
public:
    explicit CanonicalSegmentRoots(const GpuPaintPersistentHierarchyWorkingSegment& segment)
        : m_roots(&segment.roots), m_height_roots(&segment.height_roots)
    {
        const auto less = [](const auto& lhs, const auto& rhs) { return lhs.facet_id < rhs.facet_id; };
        if (!m_height_roots->empty()) {
            if (!std::is_sorted(m_height_roots->begin(), m_height_roots->end(), less)) {
                m_sorted_height_roots = *m_height_roots;
                std::sort(m_sorted_height_roots.begin(), m_sorted_height_roots.end(), less);
                m_height_roots = &m_sorted_height_roots;
            }
        } else if (!(segment.operation == GpuPaintWorkingOperation::RegionCells &&
                     std::any_of(m_roots->begin(), m_roots->end(), [](const auto& r) { return r.cx != 0; })) &&
                   !std::is_sorted(m_roots->begin(), m_roots->end(), less)) {
            m_sorted_roots = *m_roots;
            std::sort(m_sorted_roots.begin(), m_sorted_roots.end(), less);
            m_roots = &m_sorted_roots;
        }
    }

    size_t size() const { return m_height_roots->empty() ? m_roots->size() : m_height_roots->size(); }
    const GpuPaintSparseFixedPointRootGpuRecord* data() const { return m_roots->data(); }
    GpuPaintSparseFixedPointRootGpuRecord at(size_t index) const
    {
        if (m_height_roots->empty())
            return (*m_roots)[index];
        return (*m_height_roots)[index].expanded();
    }

private:
    const std::vector<GpuPaintSparseFixedPointRootGpuRecord>* m_roots;
    const GpuPaintPersistentHierarchyWorkingSegment::HeightRoots* m_height_roots;
    std::vector<GpuPaintSparseFixedPointRootGpuRecord> m_sorted_roots;
    GpuPaintPersistentHierarchyWorkingSegment::HeightRoots m_sorted_height_roots;
};

// Region members are payload, not additional source facets. Prove whole
// spans before accepting repeated facet ids or exposing append destinations.
GpuPaintPersistentHierarchyWorkingStatus validate_region_span_range(
    const GpuPaintSparseFixedPointRootGpuRecord* roots, size_t count,
    uint32_t facet_limit, uint32_t& first_facet)
{
    uint32_t previous = UINT32_MAX;
    for (size_t offset = 0u; offset < count;) {
        uint32_t span = 0u;
        first_facet = roots[offset].facet_id;
        if (!gpu_paint_region_span_valid(roots, count, offset, span) ||
            (facet_limit != 0u && first_facet >= facet_limit))
            return GpuPaintPersistentHierarchyWorkingStatus::InvalidRoot;
        if (previous != UINT32_MAX && first_facet <= previous)
            return first_facet == previous ? GpuPaintPersistentHierarchyWorkingStatus::DuplicateFacet :
                GpuPaintPersistentHierarchyWorkingStatus::InvalidRoot;
        previous = first_facet;
        offset += span;
    }
    return GpuPaintPersistentHierarchyWorkingStatus::Success;
}

void hash_u32(uint64_t& hash, uint32_t value)
{
    constexpr uint64_t kFnvPrime = 1099511628211ull;
    for (uint32_t shift = 0u; shift < 32u; shift += 8u) {
        hash ^= static_cast<uint8_t>(value >> shift);
        hash *= kFnvPrime;
    }
}
uint64_t wire_payload_hash_seed(uint32_t abi_version, uint32_t target_state)
{
    uint64_t hash = 1469598103934665603ull;
    hash_u32(hash, abi_version);
    hash_u32(hash, target_state);
    return hash;
}

void hash_wire_segment_payload(
    uint64_t& hash,
    const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord& descriptor,
    const GpuPaintSparseFixedPointRootGpuRecord* roots,
    uint32_t root_count)
{
    const uint32_t descriptor_words[] = {
        descriptor.root_offset,
        descriptor.root_count,
        descriptor.relation_dimensions,
        descriptor.sample_count,
        static_cast<uint32_t>(descriptor.brush_end_q),
        descriptor.inside_radius_q,
        descriptor.outside_radius_q,
        descriptor.precision_edge_limit_q,
        descriptor.coverage_radius_q,
        descriptor.categorical_threshold_u16,
        descriptor.error_bound_u16,
        descriptor.target_state,
        descriptor.max_lod,
        descriptor.inside_proof_enabled,
        descriptor.operation,
        descriptor.reserved2
    };
    for (uint32_t word : descriptor_words)
        hash_u32(hash, word);
    for (uint32_t root_index = 0u; root_index < root_count; ++root_index) {
        const auto& root = roots[root_index];
        const uint32_t root_words[] = {
            static_cast<uint32_t>(root.ax),
            static_cast<uint32_t>(root.ay),
            static_cast<uint32_t>(root.az),
            root.facet_id,
            static_cast<uint32_t>(root.bx),
            static_cast<uint32_t>(root.by),
            static_cast<uint32_t>(root.bz),
            root.reserved0,
            static_cast<uint32_t>(root.cx),
            static_cast<uint32_t>(root.cy),
            static_cast<uint32_t>(root.cz),
            root.reserved1,
            static_cast<uint32_t>(root.clip_a),
            static_cast<uint32_t>(root.clip_b),
            static_cast<uint32_t>(root.clip_c),
            root.clip_enabled
        };
        for (uint32_t word : root_words)
            hash_u32(hash, word);
    }
}

} // namespace

bool gpu_paint_partition_working_segment_roots(
    GpuPaintPersistentHierarchyWorkingSegment segment, uint32_t roots_per_batch,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& out_segments)
{
    if (roots_per_batch == 0u || segment.roots.empty() ||
        !gpu_paint_working_root_count_fits(segment.operation, 0u, segment.roots.size())) return false;
    if (segment.operation == GpuPaintWorkingOperation::RegionCells) {
        // The legacy singleton form can be canonicalized by facet. Packed
        // spans already have canonical order; sorting members would corrupt
        // the head's range and its Morton search proof.
        if (std::all_of(segment.roots.begin(), segment.roots.end(), [](const auto& r) { return r.cx == 0; }))
            std::sort(segment.roots.begin(), segment.roots.end(),
                [](const auto& a, const auto& b) { return a.facet_id < b.facet_id; });
        uint32_t bad_facet = UINT32_MAX;
        if (validate_region_span_range(segment.roots.data(), segment.roots.size(), 0u, bad_facet) !=
                GpuPaintPersistentHierarchyWorkingStatus::Success) return false;
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
        size_t first = 0u, cursor = 0u; uint32_t heads = 0u;
        while (cursor < segment.roots.size()) {
            cursor += gpu_paint_region_span_count(segment.roots[cursor]);
            if (++heads == roots_per_batch || cursor == segment.roots.size()) {
                GpuPaintPersistentHierarchyWorkingSegment part;
                part.operation = segment.operation; part.fixed_point = segment.fixed_point; part.coverage = segment.coverage;
                part.roots.assign(segment.roots.begin() + first, segment.roots.begin() + cursor);
                batches.emplace_back(std::move(part)); first = cursor; heads = 0u;
            }
        }
        out_segments.swap(batches);
        return true;
    }
    // Match the unsplit wire's canonical root order and duplicate rejection.
    // Otherwise splitting could disguise a malformed duplicate as two inputs.
    std::sort(segment.roots.begin(), segment.roots.end(),
        [](const auto& a, const auto& b) { return a.facet_id < b.facet_id; });
    for (size_t i = 0; i < segment.roots.size(); ++i)
        if (!(segment.operation == GpuPaintWorkingOperation::RegionCells ? gpu_paint_region_root_valid(segment.roots[i]) : (gpu_paint_sparse_fixed_point_root_is_valid(segment.roots[i]) && (segment.operation == GpuPaintWorkingOperation::Brush || segment.roots[i].clip_enabled == 0u))) ||
            (i != 0u && segment.roots[i - 1u].facet_id == segment.roots[i].facet_id)) return false;
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    batches.reserve(1u + (segment.roots.size() - 1u) / roots_per_batch);
    if (segment.roots.size() <= roots_per_batch) {
        batches.emplace_back(std::move(segment));
    } else {
        for (size_t first = 0; first < segment.roots.size();) {
            const size_t end = first + std::min<size_t>(roots_per_batch, segment.roots.size() - first);
            GpuPaintPersistentHierarchyWorkingSegment batch;
            batch.operation = segment.operation;
            batch.fixed_point = segment.fixed_point;
            batch.coverage = segment.coverage;
            batch.roots.assign(segment.roots.begin() + first, segment.roots.begin() + end);
            batches.emplace_back(std::move(batch));
            first = end;
        }
    }
    out_segments.swap(batches);
    return true;
}

GpuPaintPersistentHierarchyWorkingStatus
gpu_paint_build_persistent_hierarchy_working_wire(
    const std::vector<GpuPaintPersistentHierarchyWorkingSegment>& segments,
    uint32_t target_state,
    GpuPaintPersistentHierarchyWorkingWire& out_wire,
    GpuPaintPersistentHierarchyWorkingReport& out_report) try
{
    GpuPaintPersistentHierarchyWorkingReport report;
    if (segments.empty()) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
        out_report = report;
        return report.status;
    }
    if (!valid_target_state(target_state)) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidTargetState;
        out_report = report;
        return report.status;
    }
    if (segments.size() > std::numeric_limits<uint32_t>::max()) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::SizeOverflow;
        out_report = report;
        return report.status;
    }

    GpuPaintPersistentHierarchyWorkingWire candidate;
    candidate.target_state = target_state;
    candidate.segments.reserve(segments.size());
    candidate.prefix_payload_hashes.reserve(segments.size());
    std::set<uint32_t> union_facets;
    uint64_t root_total = 0u;
    uint64_t payload_hash = wire_payload_hash_seed(candidate.abi_version,
                                                   target_state);
    uint32_t frozen_pattern = 0u;
    uint32_t frozen_samples = 0u;
    uint16_t frozen_threshold = 0u;
    uint16_t frozen_max_lod = 0u;

    for (size_t segment_index = 0u; segment_index < segments.size(); ++segment_index) {
        report.first_segment = static_cast<uint32_t>(segment_index);
        const auto& segment = segments[segment_index];
        if (segment.operation != segments.front().operation) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
            out_report = report; return report.status;
        }
        if (!segment.fixed_point.valid() ||
            static_cast<uint32_t>(segment.operation) > static_cast<uint32_t>(GpuPaintWorkingOperation::RegionCells)) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidFixedPointContract;
            out_report = report;
            return report.status;
        }
        if (!segment.coverage.valid(segment.fixed_point)) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidCoverageContract;
            out_report = report;
            return report.status;
        }
        if (!valid_segment_root_storage(segment)) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
            out_report = report;
            return report.status;
        }
        if (segment.roots.empty() && segment.height_roots.empty()) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::EmptyRootSet;
            out_report = report;
            return report.status;
        }
        if (segment_index == 0u) {
            frozen_pattern = segment.coverage.pattern_version;
            frozen_samples = segment.coverage.sample_count;
            frozen_threshold = segment.coverage.categorical_threshold_u16;
            frozen_max_lod = segment.fixed_point.max_lod;
        } else if (segment.coverage.pattern_version != frozen_pattern ||
                   segment.coverage.sample_count != frozen_samples ||
                   segment.coverage.categorical_threshold_u16 != frozen_threshold ||
                   segment.fixed_point.max_lod != frozen_max_lod) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::IncompatibleStrokeContract;
            out_report = report;
            return report.status;
        }
        const size_t input_root_count = segment.height_roots.empty() ?
            segment.roots.size() : segment.height_roots.size();
        if (!gpu_paint_working_root_count_fits(segment.operation, root_total, input_root_count)) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::RootLimitExceeded;
            out_report = report;
            return report.status;
        }

        const CanonicalSegmentRoots roots(segment);
        const bool region = segment.operation == GpuPaintWorkingOperation::RegionCells;
        if (region) {
            report.status = validate_region_span_range(roots.data(), roots.size(), 0u, report.first_facet);
            if (report.status != GpuPaintPersistentHierarchyWorkingStatus::Success) {
                out_report = report; return report.status;
            }
        }
        uint32_t previous_facet = UINT32_MAX;
        for (size_t root_index = 0u; root_index < roots.size();
                root_index += region ? gpu_paint_region_span_count(roots.at(root_index)) : 1u) {
            const auto root = roots.at(root_index);
            report.first_facet = root.facet_id;
            if (!(segment.operation == GpuPaintWorkingOperation::RegionCells ? gpu_paint_region_root_valid(root) : (gpu_paint_sparse_fixed_point_root_is_valid(root) && (segment.operation == GpuPaintWorkingOperation::Brush || root.clip_enabled == 0u)))) {
                report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidRoot;
                out_report = report;
                return report.status;
            }
            if (previous_facet != UINT32_MAX && root.facet_id == previous_facet) {
                report.status = GpuPaintPersistentHierarchyWorkingStatus::DuplicateFacet;
                out_report = report;
                return report.status;
            }
            previous_facet = root.facet_id;
            union_facets.insert(root.facet_id);
        }

        if (candidate.roots.size() > std::numeric_limits<uint32_t>::max() - roots.size()) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::SizeOverflow;
            out_report = report;
            return report.status;
        }
        GpuPaintPersistentHierarchyWorkingSegmentGpuRecord descriptor;
        descriptor.root_offset = static_cast<uint32_t>(candidate.roots.size());
        descriptor.root_count = static_cast<uint32_t>(roots.size());
        descriptor.relation_dimensions = segment.fixed_point.relation_dimensions;
        descriptor.sample_count = segment.coverage.sample_count;
        descriptor.brush_end_q = segment.fixed_point.brush_end_q;
        descriptor.inside_radius_q = segment.fixed_point.inside_radius_q;
        descriptor.outside_radius_q = segment.fixed_point.outside_radius_q;
        descriptor.precision_edge_limit_q = segment.fixed_point.precision_edge_limit_q;
        descriptor.coverage_radius_q = segment.coverage.coverage_radius_q;
        descriptor.categorical_threshold_u16 = segment.coverage.categorical_threshold_u16;
        descriptor.error_bound_u16 = coverage_error_bound(segment.coverage.sample_count);
        descriptor.target_state = target_state;
        descriptor.max_lod = segment.fixed_point.max_lod;
        descriptor.inside_proof_enabled = segment.fixed_point.inside_proof_enabled;
        descriptor.operation = static_cast<uint32_t>(segment.operation);
        if (descriptor.error_bound_u16 == 0u) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidCoverageContract;
            out_report = report;
            return report.status;
        }
        candidate.segments.emplace_back(descriptor);
        for (size_t root_index = 0u; root_index < roots.size(); ++root_index)
            candidate.roots.emplace_back(roots.at(root_index));
        hash_wire_segment_payload(payload_hash, descriptor,
                                  candidate.roots.data() + descriptor.root_offset,
                                  descriptor.root_count);
        candidate.prefix_payload_hashes.emplace_back(payload_hash);
        root_total += roots.size();
    }

    const uint32_t union_limit = gpu_paint_working_union_limit(segments.front().operation);
    if (union_facets.size() > union_limit) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::FrontierLimitExceeded;
        out_report = report;
        return report.status;
    }
    const bool height_frontier = segments.front().operation == GpuPaintWorkingOperation::HeightRange;
    if (height_frontier)
        candidate.initial_height_facets.reserve(union_facets.size());
    else
        candidate.initial_frontier.reserve(union_facets.size());
    for (uint32_t facet : union_facets) {
        if (height_frontier) {
            candidate.initial_height_facets.emplace_back(facet);
            continue;
        }
        GpuPaintPersistentHierarchyWorkingFrontierGpuRecord record;
        record.facet_id = facet;
        record.node_index = facet;
        record.reserved =
            kGpuPaintPersistentHierarchyWorkingFrontierFullReplay;
        candidate.initial_frontier.emplace_back(record);
    }

    report.status = GpuPaintPersistentHierarchyWorkingStatus::Success;
    report.segment_count = static_cast<uint32_t>(candidate.segments.size());
    report.root_record_count = static_cast<uint32_t>(candidate.roots.size());
    report.union_root_count = static_cast<uint32_t>(candidate.initial_frontier_count());
    report.segment_cell_test_budget =
        static_cast<uint64_t>(report.segment_count) * union_limit;
    report.first_segment = UINT32_MAX;
    report.first_facet = UINT32_MAX;
    out_wire = std::move(candidate);
    out_report = report;
    return report.status;
} catch (const std::bad_alloc&) {
    out_report = {};
    out_report.status = GpuPaintPersistentHierarchyWorkingStatus::AdmissionRejected;
    return out_report.status;
}

uint32_t gpu_paint_prune_overwritten_height_roots(
    GpuPaintPersistentHierarchyWorkingWire& wire,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& contracts,
    size_t sample_begin, const GpuPaintWorkingPageArchive& baseline)
{
    if (sample_begin == 0u || sample_begin >= wire.segments.size() ||
        wire.segments.size() != contracts.size() || wire.prefix_payload_hashes.size() != contracts.size() ||
        !wire.initial_frontier.empty() || wire.initial_height_facets.size() >= wire.roots.size() ||
        wire.abi_version != kGpuPaintPersistentHierarchyWorkingAbiVersion)
        return 0u;

    // Do all validation and fallible allocation before touching the accepted
    // prefix. A missing proof just keeps the original, append-only wire.
    SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Scratch> inside;
    const auto previous_rejections = surface_paint_host_memory_thread_rejections();
    try {
        inside.resize((uint64_t(baseline.source_root_count) + 31u) / 32u, 0u);
    } catch (const std::bad_alloc&) {
        surface_paint_host_memory_thread_rejections() = previous_rejections;
        return 0u;
    }
    size_t offset = 0u;
    uint32_t last_id = 0u;
    for (size_t i = 0; i < wire.segments.size(); ++i) {
        const auto& d = wire.segments[i];
        if (d.operation != uint32_t(GpuPaintWorkingOperation::HeightRange) || d.target_state != wire.target_state ||
            d.inside_proof_enabled != 1u || d.inside_radius_q > d.outside_radius_q ||
            d.outside_radius_q > uint32_t(kGpuPaintSparseFixedPointCoordinateLimit) ||
            d.root_count == 0u || d.root_offset != offset || d.root_count > wire.roots.size() - offset ||
            !contracts[i].height_roots.empty() || !contracts[i].roots.empty())
            return 0u;
        for (uint32_t j = 0; j < d.root_count; ++j, ++offset) {
            const auto& root = wire.roots[offset];
            if (root.facet_id >= baseline.source_root_count || root.clip_enabled ||
                !gpu_paint_sparse_fixed_point_root_is_valid(root)) return 0u;
            if (i < sample_begin) continue;
            // A repeated sample is canonical and contains each facet once.
            if ((i > sample_begin || j != 0u) && root.facet_id <= last_id) return 0u;
            last_id = root.facet_id;
            const auto radius = int32_t(d.inside_radius_q);
            if (std::min({root.az, root.bz, root.cz}) >= -radius &&
                std::max({root.az, root.bz, root.cz}) <= radius)
                inside[last_id / 32u] |= 1u << (last_id % 32u);
        }
    }
    if (offset != wire.roots.size()) return 0u;
    const auto covered = [&](uint32_t id) { return (inside[id / 32u] & (1u << (id % 32u))) != 0u; };
    const size_t old_roots = wire.roots.size();
    size_t dst = 0u, next_root = 0u, first_changed = wire.segments.size();
    bool can_join = false;
    for (size_t i = 0; i < wire.segments.size(); ++i) {
        auto d = wire.segments[i];
        const auto begin = next_root;
        bool empty_unit = i >= sample_begin;
        for (uint32_t j = 0; j < d.root_count; ++j) {
            const size_t src = size_t(d.root_offset) + j;
            const auto& root = wire.roots[src];
            if (i < sample_begin && covered(root.facet_id)) {
                first_changed = std::min(first_changed, dst);
                continue;
            }
            if (empty_unit) {
                const auto* base = baseline.root(root.facet_id);
                empty_unit = covered(root.facet_id) && (!base || !base->blocks || base->blocks->empty());
            }
            if (next_root != src) wire.roots[next_root] = root;
            ++next_root;
        }
        if (next_root == begin) continue;
        d.root_offset = uint32_t(begin);
        d.root_count = uint32_t(next_root - begin);
        // Only merge adjacent packets of this same sample when all previous
        // writes to these facets were removed and no archive pins are needed.
        // Each root costs one work unit, so the root cap also bounds work.
        if (can_join && empty_unit) {
            auto& prev = wire.segments[dst - 1u];
            auto same = d;
            same.root_offset = prev.root_offset;
            same.root_count = prev.root_count;
            if (uint64_t(prev.root_count) + d.root_count <= kGpuPaintHeightRangeRootsPerBatch &&
                std::memcmp(&same, &prev, sizeof(prev)) == 0) {
                prev.root_count += d.root_count;
                first_changed = std::min(first_changed, dst - 1u);
                continue;
            }
        }
        can_join = empty_unit;
        wire.segments[dst] = d;
        if (dst != i) contracts[dst] = std::move(contracts[i]);
        ++dst;
    }
    // No facet was removed from the union. Keep the frontier and visit epochs,
    // and rehash only the changed suffix before accepting the new serial.
    wire.segments.resize(dst);
    contracts.resize(dst);
    wire.roots.resize(next_root);
    wire.prefix_payload_hashes.resize(dst);
    if (first_changed < dst) {
        uint64_t hash = first_changed ? wire.prefix_payload_hashes[first_changed - 1u] :
            wire_payload_hash_seed(wire.abi_version, wire.target_state);
        for (size_t i = first_changed; i < dst; ++i) {
            const auto& d = wire.segments[i];
            hash_wire_segment_payload(hash, d, wire.roots.data() + d.root_offset, d.root_count);
            wire.prefix_payload_hashes[i] = hash;
        }
    }
    return uint32_t(old_roots - next_root);
}

GpuPaintPersistentHierarchyWorkingStatus
gpu_paint_append_persistent_hierarchy_working_wire(
    const GpuPaintPersistentHierarchyWorkingSegment& segment,
    uint32_t target_state,
    uint32_t source_facet_count,
    GpuPaintPersistentHierarchyWorkingWire& wire,
    GpuPaintPersistentHierarchyWorkingWireAppendState& append_state,
    GpuPaintPersistentHierarchyWorkingReport& out_report) try
{
    GpuPaintPersistentHierarchyWorkingReport report;
    if (!valid_target_state(target_state)) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidTargetState;
        out_report = report;
        return report.status;
    }
    if (source_facet_count == 0u) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
        out_report = report;
        return report.status;
    }

    const bool first_segment = wire.segments.empty();
    if (first_segment) {
        if (!wire.roots.empty() || wire.initial_frontier_count() != 0u ||
            !wire.prefix_payload_hashes.empty() || append_state.initialized) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
            out_report = report;
            return report.status;
        }
    } else if (wire.abi_version != kGpuPaintPersistentHierarchyWorkingAbiVersion ||
               !wire.valid_initial_frontier_storage() ||
               wire.target_state != target_state || !append_state.initialized ||
               wire.segments.front().operation != static_cast<uint32_t>(segment.operation) ||
               append_state.source_facet_count != source_facet_count ||
               append_state.frontier_visit_epochs.size() != source_facet_count ||
               append_state.target_state != target_state ||
               wire.prefix_payload_hashes.size() != wire.segments.size()) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
        out_report = report;
        return report.status;
    }
    if (wire.segments.size() >= std::numeric_limits<uint32_t>::max()) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::SizeOverflow;
        out_report = report;
        return report.status;
    }
    report.first_segment = static_cast<uint32_t>(wire.segments.size());
    if (!segment.fixed_point.valid() ||
            static_cast<uint32_t>(segment.operation) > static_cast<uint32_t>(GpuPaintWorkingOperation::RegionCells)) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidFixedPointContract;
        out_report = report;
        return report.status;
    }
    if (!segment.coverage.valid(segment.fixed_point)) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidCoverageContract;
        out_report = report;
        return report.status;
    }
    if (!valid_segment_root_storage(segment)) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
        out_report = report;
        return report.status;
    }
    if (segment.roots.empty() && segment.height_roots.empty()) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::EmptyRootSet;
        out_report = report;
        return report.status;
    }
    if (!first_segment &&
        (segment.coverage.pattern_version != append_state.coverage_pattern_version ||
         segment.coverage.sample_count != append_state.coverage_sample_count ||
         segment.coverage.categorical_threshold_u16 !=
             append_state.coverage_threshold_u16 ||
         segment.fixed_point.max_lod != append_state.max_lod)) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::IncompatibleStrokeContract;
        out_report = report;
        return report.status;
    }
    const size_t input_root_count = segment.height_roots.empty() ?
        segment.roots.size() : segment.height_roots.size();
    if (!gpu_paint_working_root_count_fits(segment.operation, wire.roots.size(), input_root_count)) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::RootLimitExceeded;
        out_report = report;
        return report.status;
    }

    const CanonicalSegmentRoots canonical_roots(segment);
    const bool region = segment.operation == GpuPaintWorkingOperation::RegionCells;
    if (region) {
        report.status = validate_region_span_range(canonical_roots.data(), canonical_roots.size(),
            source_facet_count, report.first_facet);
        if (report.status != GpuPaintPersistentHierarchyWorkingStatus::Success) {
            out_report = report; return report.status;
        }
    }
    uint32_t previous_facet = UINT32_MAX;
    uint32_t appended_frontier_count = 0u;
    for (size_t root_index = 0u; root_index < canonical_roots.size();
            root_index += region ? gpu_paint_region_span_count(canonical_roots.at(root_index)) : 1u) {
        const auto root = canonical_roots.at(root_index);
        report.first_facet = root.facet_id;
        if (!(segment.operation == GpuPaintWorkingOperation::RegionCells ? gpu_paint_region_root_valid(root) : (gpu_paint_sparse_fixed_point_root_is_valid(root) && (segment.operation == GpuPaintWorkingOperation::Brush || root.clip_enabled == 0u))) ||
            root.facet_id >= source_facet_count) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidRoot;
            out_report = report;
            return report.status;
        }
        if (previous_facet != UINT32_MAX && root.facet_id == previous_facet) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::DuplicateFacet;
            out_report = report;
            return report.status;
        }
        previous_facet = root.facet_id;
        if (first_segment ||
            append_state.frontier_visit_epochs[root.facet_id] !=
                append_state.frontier_epoch)
            ++appended_frontier_count;
    }
    if (wire.roots.size() > std::numeric_limits<uint32_t>::max() -
            canonical_roots.size()) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::SizeOverflow;
        out_report = report;
        return report.status;
    }
    const uint32_t union_limit = gpu_paint_working_union_limit(segment.operation);
    if (appended_frontier_count > union_limit ||
        wire.initial_frontier_count() > union_limit ||
        wire.initial_frontier_count() > static_cast<size_t>(union_limit) - appended_frontier_count) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::FrontierLimitExceeded;
        out_report = report;
        return report.status;
    }

    GpuPaintPersistentHierarchyWorkingSegmentGpuRecord descriptor;
    descriptor.root_offset = static_cast<uint32_t>(wire.roots.size());
    descriptor.root_count = static_cast<uint32_t>(canonical_roots.size());
    descriptor.relation_dimensions = segment.fixed_point.relation_dimensions;
    descriptor.sample_count = segment.coverage.sample_count;
    descriptor.brush_end_q = segment.fixed_point.brush_end_q;
    descriptor.inside_radius_q = segment.fixed_point.inside_radius_q;
    descriptor.outside_radius_q = segment.fixed_point.outside_radius_q;
    descriptor.precision_edge_limit_q = segment.fixed_point.precision_edge_limit_q;
    descriptor.coverage_radius_q = segment.coverage.coverage_radius_q;
    descriptor.categorical_threshold_u16 = segment.coverage.categorical_threshold_u16;
    descriptor.error_bound_u16 = coverage_error_bound(segment.coverage.sample_count);
    descriptor.target_state = target_state;
    descriptor.max_lod = segment.fixed_point.max_lod;
    descriptor.inside_proof_enabled = segment.fixed_point.inside_proof_enabled;
    descriptor.operation = static_cast<uint32_t>(segment.operation);
    if (descriptor.error_bound_u16 == 0u) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidCoverageContract;
        out_report = report;
        return report.status;
    }

    // Reserve all destinations before publishing any descriptor or epoch.
    // Capacity changes may survive rejection; the accepted payload and hash do
    // not. Grow geometrically so singleton batches do not copy the whole wire.
    const auto reserve_append = [](auto& records, size_t required, size_t limit) {
        if (required > records.capacity()) {
            const size_t grown = records.capacity() + std::max<size_t>(64u, records.capacity() / 2u);
            records.reserve(std::min(limit, std::max(required, grown)));
        }
    };
    reserve_append(wire.segments, wire.segments.size() + 1u,
                   std::numeric_limits<uint32_t>::max());
    reserve_append(wire.roots, wire.roots.size() + canonical_roots.size(),
                   gpu_paint_working_root_limit(segment.operation));
    reserve_append(wire.prefix_payload_hashes, wire.prefix_payload_hashes.size() + 1u,
                   std::numeric_limits<uint32_t>::max());
    const bool height_frontier = segment.operation == GpuPaintWorkingOperation::HeightRange;
    if (height_frontier)
        reserve_append(wire.initial_height_facets,
                       wire.initial_height_facets.size() + appended_frontier_count,
                       union_limit);
    else
        reserve_append(wire.initial_frontier,
                       wire.initial_frontier.size() + appended_frontier_count,
                       union_limit);

    if (first_segment) {
        if (append_state.frontier_visit_epochs.size() != source_facet_count)
            append_state.frontier_visit_epochs.assign(source_facet_count, 0u);
        append_state.source_facet_count = source_facet_count;
        append_state.target_state = target_state;
        append_state.coverage_pattern_version = segment.coverage.pattern_version;
        append_state.coverage_sample_count = segment.coverage.sample_count;
        append_state.coverage_threshold_u16 =
            segment.coverage.categorical_threshold_u16;
        append_state.max_lod = segment.fixed_point.max_lod;
        append_state.initialized = true;
        wire.abi_version = kGpuPaintPersistentHierarchyWorkingAbiVersion;
        wire.target_state = target_state;
    }

    const uint64_t payload_hash = first_segment ?
        wire_payload_hash_seed(wire.abi_version, target_state) :
        wire.prefix_payload_hashes.back();
    wire.segments.emplace_back(descriptor);
    for (size_t root_index = 0u; root_index < canonical_roots.size(); ++root_index)
        wire.roots.emplace_back(canonical_roots.at(root_index));
    uint64_t next_payload_hash = payload_hash;
    hash_wire_segment_payload(next_payload_hash, descriptor,
                              wire.roots.data() + descriptor.root_offset,
                              static_cast<uint32_t>(canonical_roots.size()));
    wire.prefix_payload_hashes.emplace_back(next_payload_hash);
    for (size_t root_index = 0u; root_index < canonical_roots.size();
            root_index += region ? gpu_paint_region_span_count(canonical_roots.at(root_index)) : 1u) {
        const auto root = canonical_roots.at(root_index);
        uint32_t& visit_epoch = append_state.frontier_visit_epochs[root.facet_id];
        if (visit_epoch == append_state.frontier_epoch)
            continue;
        visit_epoch = append_state.frontier_epoch;
        if (height_frontier) {
            wire.initial_height_facets.emplace_back(root.facet_id);
            continue;
        }
        GpuPaintPersistentHierarchyWorkingFrontierGpuRecord record;
        record.facet_id = root.facet_id;
        record.node_index = root.facet_id;
        record.reserved =
            kGpuPaintPersistentHierarchyWorkingFrontierFullReplay;
        wire.initial_frontier.emplace_back(record);
    }

    report.status = GpuPaintPersistentHierarchyWorkingStatus::Success;
    report.segment_count = static_cast<uint32_t>(wire.segments.size());
    report.root_record_count = static_cast<uint32_t>(wire.roots.size());
    report.union_root_count = static_cast<uint32_t>(wire.initial_frontier_count());
    report.appended_root_record_count = static_cast<uint32_t>(canonical_roots.size());
    report.appended_frontier_count = appended_frontier_count;
    report.segment_cell_test_budget =
        static_cast<uint64_t>(report.segment_count) *
        union_limit;
    report.first_segment = UINT32_MAX;
    report.first_facet = UINT32_MAX;
    out_report = report;
    return report.status;
} catch (const std::bad_alloc&) {
    out_report = {};
    out_report.status = GpuPaintPersistentHierarchyWorkingStatus::AdmissionRejected;
    return out_report.status;
}

GpuPaintPersistentHierarchyWorkingStatus
gpu_paint_compact_persistent_hierarchy_working_wire_prefix(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    const GpuPaintPersistentHierarchyWorkingWireAppendState& append_state,
    uint32_t remove_segment_count,
    uint32_t source_facet_count,
    GpuPaintPersistentHierarchyWorkingWire& out_wire,
    GpuPaintPersistentHierarchyWorkingWireAppendState& out_append_state,
    GpuPaintPersistentHierarchyWorkingReport& out_report) try
{
    GpuPaintPersistentHierarchyWorkingReport report;
    if (wire.abi_version != kGpuPaintPersistentHierarchyWorkingAbiVersion ||
        !valid_target_state(wire.target_state) || source_facet_count == 0u ||
        !wire.valid_initial_frontier_storage() ||
        !append_state.initialized ||
        append_state.source_facet_count != source_facet_count ||
        append_state.target_state != wire.target_state ||
        append_state.frontier_visit_epochs.size() != source_facet_count ||
        wire.segments.size() != wire.prefix_payload_hashes.size() ||
        remove_segment_count == 0u ||
        remove_segment_count >= wire.segments.size()) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
        out_report = report;
        return report.status;
    }

    const auto& first_retained = wire.segments[remove_segment_count];
    if (first_retained.root_offset > wire.roots.size()) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidRoot;
        report.first_segment = remove_segment_count;
        out_report = report;
        return report.status;
    }
    const uint32_t removed_root_count = first_retained.root_offset;

    GpuPaintPersistentHierarchyWorkingWire compacted;
    compacted.abi_version = wire.abi_version;
    compacted.target_state = wire.target_state;
    compacted.segments.reserve(wire.segments.size() - remove_segment_count);
    compacted.roots.reserve(wire.roots.size() - removed_root_count);
    compacted.prefix_payload_hashes.reserve(
        wire.prefix_payload_hashes.size() - remove_segment_count);

    GpuPaintPersistentHierarchyWorkingWireAppendState compacted_state =
        append_state;
    compacted_state.reset();
    if (compacted_state.frontier_visit_epochs.size() != source_facet_count)
        compacted_state.frontier_visit_epochs.assign(source_facet_count, 0u);
    compacted_state.source_facet_count = source_facet_count;
    compacted_state.target_state = wire.target_state;
    compacted_state.coverage_pattern_version =
        append_state.coverage_pattern_version;
    compacted_state.coverage_sample_count = append_state.coverage_sample_count;
    compacted_state.coverage_threshold_u16 =
        append_state.coverage_threshold_u16;
    compacted_state.max_lod = append_state.max_lod;
    compacted_state.initialized = true;

    uint64_t payload_hash = wire_payload_hash_seed(
        compacted.abi_version, compacted.target_state);
    for (uint32_t old_segment_index = remove_segment_count;
         old_segment_index < wire.segments.size(); ++old_segment_index) {
        const auto& old_descriptor = wire.segments[old_segment_index];
        report.first_segment = old_segment_index;
        if (old_descriptor.operation != wire.segments.front().operation ||
            old_descriptor.target_state != wire.target_state ||
            old_descriptor.sample_count !=
                compacted_state.coverage_sample_count ||
            old_descriptor.categorical_threshold_u16 !=
                compacted_state.coverage_threshold_u16 ||
            old_descriptor.max_lod != compacted_state.max_lod ||
            old_descriptor.root_count == 0u ||
            old_descriptor.root_offset > wire.roots.size() ||
            old_descriptor.root_count >
                wire.roots.size() - old_descriptor.root_offset ||
            old_descriptor.root_offset < removed_root_count) {
            report.status =
                GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
            out_report = report;
            return report.status;
        }
        if (!gpu_paint_working_root_count_fits(
                static_cast<GpuPaintWorkingOperation>(old_descriptor.operation),
                compacted.roots.size(), old_descriptor.root_count)) {
            report.status =
                GpuPaintPersistentHierarchyWorkingStatus::RootLimitExceeded;
            out_report = report;
            return report.status;
        }

        GpuPaintPersistentHierarchyWorkingSegmentGpuRecord descriptor =
            old_descriptor;
        descriptor.root_offset = static_cast<uint32_t>(compacted.roots.size());
        const auto roots_begin =
            wire.roots.begin() + old_descriptor.root_offset;
        const auto roots_end = roots_begin + old_descriptor.root_count;
        const bool region = descriptor.operation == static_cast<uint32_t>(GpuPaintWorkingOperation::RegionCells);
        if (region) {
            report.status = validate_region_span_range(wire.roots.data() + old_descriptor.root_offset,
                old_descriptor.root_count, source_facet_count, report.first_facet);
            if (report.status != GpuPaintPersistentHierarchyWorkingStatus::Success) {
                out_report = report; return report.status;
            }
        }
        if (!region) {
            uint32_t previous_facet = UINT32_MAX;
            for (auto root_it = roots_begin; root_it != roots_end; ++root_it) {
                const auto& root = *root_it;
                report.first_facet = root.facet_id;
                if (!gpu_paint_sparse_fixed_point_root_is_valid(root) ||
                    root.facet_id >= source_facet_count ||
                    (previous_facet != UINT32_MAX && root.facet_id <= previous_facet)) {
                    report.status = root.facet_id == previous_facet ?
                        GpuPaintPersistentHierarchyWorkingStatus::DuplicateFacet :
                        GpuPaintPersistentHierarchyWorkingStatus::InvalidRoot;
                    out_report = report;
                    return report.status;
                }
                previous_facet = root.facet_id;
            }
        }

        compacted.segments.emplace_back(descriptor);
        compacted.roots.insert(compacted.roots.end(), roots_begin, roots_end);
        hash_wire_segment_payload(
            payload_hash, descriptor, &compacted.roots[descriptor.root_offset],
            descriptor.root_count);
        compacted.prefix_payload_hashes.emplace_back(payload_hash);
        // Member scalar payloads were validated with their complete span.
        // Only heads contribute facet epochs/frontier entries.
        for (auto root_it = roots_begin; root_it != roots_end;
                root_it += region ? gpu_paint_region_span_count(*root_it) : 1u) {
            uint32_t& epoch =
                compacted_state.frontier_visit_epochs[root_it->facet_id];
            if (epoch == compacted_state.frontier_epoch)
                continue;
            epoch = compacted_state.frontier_epoch;
            if (descriptor.operation == static_cast<uint32_t>(GpuPaintWorkingOperation::HeightRange)) {
                compacted.initial_height_facets.emplace_back(root_it->facet_id);
                continue;
            }
            GpuPaintPersistentHierarchyWorkingFrontierGpuRecord frontier;
            frontier.facet_id = root_it->facet_id;
            frontier.node_index = root_it->facet_id;
            frontier.reserved =
                kGpuPaintPersistentHierarchyWorkingFrontierFullReplay;
            compacted.initial_frontier.emplace_back(frontier);
        }
    }
    const uint32_t union_limit = gpu_paint_working_union_limit(
        static_cast<GpuPaintWorkingOperation>(first_retained.operation));
    if (compacted.initial_frontier_count() > union_limit) {
        report.status =
            GpuPaintPersistentHierarchyWorkingStatus::FrontierLimitExceeded;
        out_report = report;
        return report.status;
    }

    report.status = GpuPaintPersistentHierarchyWorkingStatus::Success;
    report.segment_count = static_cast<uint32_t>(compacted.segments.size());
    report.root_record_count = static_cast<uint32_t>(compacted.roots.size());
    report.union_root_count =
        static_cast<uint32_t>(compacted.initial_frontier_count());
    report.compacted_segment_count = remove_segment_count;
    report.compacted_root_record_count = removed_root_count;
    report.segment_cell_test_budget =
        static_cast<uint64_t>(report.segment_count) *
        union_limit;
    report.first_segment = UINT32_MAX;
    report.first_facet = UINT32_MAX;
    out_wire = std::move(compacted);
    out_append_state = std::move(compacted_state);
    out_report = report;
    return report.status;
} catch (const std::bad_alloc&) {
    out_report = {};
    out_report.status = GpuPaintPersistentHierarchyWorkingStatus::AdmissionRejected;
    return out_report.status;
}

GpuPaintPersistentHierarchyWorkingStatus
gpu_paint_build_persistent_hierarchy_working_history_index(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t facet_count,
    GpuPaintPersistentHierarchyWorkingHistoryIndex& out_index,
    GpuPaintPersistentHierarchyWorkingReport& out_report)
{
    GpuPaintPersistentHierarchyWorkingReport report;
    if (facet_count == 0u || wire.segments.empty()) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
        out_report = report;
        return report.status;
    }

    GpuPaintPersistentHierarchyWorkingHistoryIndex candidate;
    std::vector<uint32_t> counts(facet_count, 0u);
    for (uint32_t segment_index = 0u; segment_index < wire.segments.size();
         ++segment_index) {
        const auto& descriptor = wire.segments[segment_index];
        if (descriptor.root_offset > wire.roots.size() ||
            descriptor.root_count > wire.roots.size() - descriptor.root_offset) {
            report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidRoot;
            report.first_segment = segment_index;
            out_report = report;
            return report.status;
        }
        const bool region = descriptor.operation == uint32_t(GpuPaintWorkingOperation::RegionCells);
        if (region) {
            if (descriptor.root_count == 0u) {
                report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidRoot;
                report.first_segment = segment_index;
                out_report = report;
                return report.status;
            }
            report.status = validate_region_span_range(wire.roots.data() + descriptor.root_offset,
                descriptor.root_count, facet_count, report.first_facet);
            if (report.status != GpuPaintPersistentHierarchyWorkingStatus::Success) {
                report.first_segment = segment_index;
                out_report = report;
                return report.status;
            }
        }
        for (uint32_t root = 0u; root < descriptor.root_count;
                root += region ? gpu_paint_region_span_count(wire.roots[descriptor.root_offset + root]) : 1u) {
            const uint32_t facet =
                wire.roots[descriptor.root_offset + root].facet_id;
            if (facet >= facet_count) {
                report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidRoot;
                report.first_segment = segment_index;
                report.first_facet = facet;
                out_report = report;
                return report.status;
            }
            ++counts[facet];
        }
    }

    candidate.facet_segment_offsets.assign(
        static_cast<size_t>(facet_count) + 1u, 0u);
    for (uint32_t facet = 0u; facet < facet_count; ++facet)
        candidate.facet_segment_offsets[facet + 1u] =
            candidate.facet_segment_offsets[facet] + counts[facet];

    candidate.facet_segment_indices.assign(
        candidate.facet_segment_offsets[facet_count], 0u);
    std::vector<uint32_t> cursor(
        candidate.facet_segment_offsets.begin(),
        candidate.facet_segment_offsets.begin() + facet_count);
    for (uint32_t segment_index = 0u; segment_index < wire.segments.size();
         ++segment_index) {
        const auto& descriptor = wire.segments[segment_index];
        const bool region = descriptor.operation == uint32_t(GpuPaintWorkingOperation::RegionCells);
        for (uint32_t root = 0u; root < descriptor.root_count;
                root += region ? gpu_paint_region_span_count(wire.roots[descriptor.root_offset + root]) : 1u) {
            const uint32_t facet =
                wire.roots[descriptor.root_offset + root].facet_id;
            candidate.facet_segment_indices[cursor[facet]++] = segment_index;
        }
    }

    report.status = GpuPaintPersistentHierarchyWorkingStatus::Success;
    report.segment_count = static_cast<uint32_t>(wire.segments.size());
    report.root_record_count = static_cast<uint32_t>(wire.roots.size());
    report.union_root_count = facet_count;
    report.first_segment = UINT32_MAX;
    report.first_facet = UINT32_MAX;
    out_index = std::move(candidate);
    out_report = report;
    return report.status;
}

namespace {

constexpr char kGpuPaintWireDumpMagic[8] = {'P', '4', 'H', 'W', 'I', 'R', 'E', '1'};
constexpr uint32_t kGpuPaintWireDumpVersion = 3u;
constexpr size_t kGpuPaintWireDumpMaxSegments = 16384u;
constexpr size_t kGpuPaintWireDumpMaxRoots = 16u * 1024u * 1024u;

bool write_scalar(std::ofstream& out, const uint32_t& value)
{
    out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    return out.good();
}

bool write_scalar(std::ofstream& out, const uint64_t& value)
{
    out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    return out.good();
}

bool read_scalar(std::ifstream& in, uint32_t& value)
{
    in.read(reinterpret_cast<char*>(&value), sizeof(value));
    return in.good();
}

bool read_scalar(std::ifstream& in, uint64_t& value)
{
    in.read(reinterpret_cast<char*>(&value), sizeof(value));
    return in.good();
}

} // namespace

bool gpu_paint_persistent_hierarchy_working_dump_wire(
    const std::vector<GpuPaintPersistentHierarchyWorkingSegment>& segments,
    uint32_t target_state,
    uint64_t stroke_id,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t update_serial,
    const std::string& path,
    std::string& out_error,
    const GpuPaintPersistentHierarchyWorkingWire* retained_wire)
{
    if (segments.empty() || segments.size() > kGpuPaintWireDumpMaxSegments) {
        out_error = "invalid segment count for wire dump";
        return false;
    }

    // Contract-only RegionCells use the already-owned exact execution roots.
    // Validate all spans before touching the destination; diagnostics never
    // require a second complete copy of the selected members.
    for(size_t i=0;i<segments.size();++i) {
        if(segments[i].operation!=GpuPaintWorkingOperation::RegionCells || !segments[i].roots.empty())continue;
        if(!retained_wire || retained_wire->segments.size()!=segments.size() ||
            retained_wire->segments[i].operation!=uint32_t(GpuPaintWorkingOperation::RegionCells) ||
            !retained_wire->segments[i].root_count ||
            retained_wire->segments[i].root_offset>retained_wire->roots.size() ||
            retained_wire->segments[i].root_count>retained_wire->roots.size()-retained_wire->segments[i].root_offset) {
            out_error="missing exact RegionCells dump roots";return false;
        }
    }

    const std::filesystem::path destination(path);
    const std::filesystem::path parent = destination.parent_path();
    if (!parent.empty()) {
        std::error_code create_error;
        std::filesystem::create_directories(parent, create_error);
        if (create_error) {
            out_error = "cannot create wire dump directory: " +
                create_error.message();
            return false;
        }
    }

    const std::string tmp_path = path + ".tmp";
    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        out_error = "cannot open wire dump file";
        return false;
    }
    out.write(kGpuPaintWireDumpMagic, sizeof(kGpuPaintWireDumpMagic));
    if (!write_scalar(out, kGpuPaintWireDumpVersion) ||
        !write_scalar(out, target_state) ||
        !write_scalar(out, stroke_id) ||
        !write_scalar(out, mesh_revision) ||
        !write_scalar(out, domain_revision) ||
        !write_scalar(out, base_commit_revision) ||
        !write_scalar(out, update_serial) ||
        !write_scalar(out, static_cast<uint32_t>(segments.size())) ||
        !write_scalar(out, 0u)) {
        out.close();
        std::remove(tmp_path.c_str());
        out_error = "failed to write wire dump header";
        return false;
    }

    for (size_t i=0;i<segments.size();++i) {
        const auto& segment=segments[i];
        const bool wire_roots=segment.operation==GpuPaintWorkingOperation::RegionCells && segment.roots.empty();
        out.write(reinterpret_cast<const char*>(&segment.fixed_point),
                  sizeof(segment.fixed_point));
        out.write(reinterpret_cast<const char*>(&segment.coverage),
                  sizeof(segment.coverage));
        const size_t root_count = wire_roots ? retained_wire->segments[i].root_count :
            segment.operation == GpuPaintWorkingOperation::HeightRange &&
            segment.roots.empty() ? segment.height_roots.size() : segment.roots.size();
        if (!out || root_count > kGpuPaintWireDumpMaxRoots ||
            !write_scalar(out, static_cast<uint32_t>(segment.operation)) ||
            !write_scalar(out, static_cast<uint32_t>(root_count))) {
            out.close();
            std::remove(tmp_path.c_str());
            out_error = "failed to write wire dump segment";
            return false;
        }
        if(wire_roots) {
            const auto* roots=retained_wire->roots.data()+retained_wire->segments[i].root_offset;
            out.write(reinterpret_cast<const char*>(roots),static_cast<std::streamsize>(root_count*sizeof(*roots)));
        } else if (!segment.roots.empty()) {
            out.write(reinterpret_cast<const char*>(segment.roots.data()),
                      static_cast<std::streamsize>(segment.roots.size() *
                          sizeof(segment.roots.front())));
        } else if (segment.operation == GpuPaintWorkingOperation::HeightRange) {
            // Stored height batches keep only compact staging records after
            // wire admission. Expand one record at a time to preserve the
            // existing dump ABI without retaining a second large vector.
            for (const auto& compact : segment.height_roots) {
                const auto expanded = compact.expanded();
                out.write(reinterpret_cast<const char*>(&expanded),
                          sizeof(expanded));
            }
        }
        if (!out) {
            out.close();
            std::remove(tmp_path.c_str());
            out_error = "failed to write wire dump roots";
            return false;
        }
    }
    out.close();
    if (std::remove(path.c_str()) != 0 && std::ifstream(path)) {
        std::remove(tmp_path.c_str());
        out_error = "cannot replace existing wire dump file";
        return false;
    }
    if (std::rename(tmp_path.c_str(), path.c_str()) != 0) {
        std::remove(tmp_path.c_str());
        out_error = "cannot finalize wire dump file";
        return false;
    }
    out_error.clear();
    return true;
}

bool gpu_paint_persistent_hierarchy_working_load_wire(
    const std::string& path,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& out_segments,
    uint32_t& out_target_state,
    uint64_t& out_stroke_id,
    uint64_t& out_mesh_revision,
    uint64_t& out_domain_revision,
    uint64_t& out_base_commit_revision,
    uint64_t& out_update_serial,
    std::string& out_error)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        out_error = "cannot open wire dump file";
        return false;
    }
    char magic[sizeof(kGpuPaintWireDumpMagic)] = {};
    in.read(magic, sizeof(magic));
    if (!in || std::memcmp(magic, kGpuPaintWireDumpMagic, sizeof(magic)) != 0) {
        out_error = "not a persistent hierarchy wire dump";
        return false;
    }
    uint32_t version = 0u;
    uint32_t segment_count = 0u;
    uint32_t reserved = 0u;
    if (!read_scalar(in, version) || (version < 1u || version > kGpuPaintWireDumpVersion) ||
        !read_scalar(in, out_target_state) ||
        !read_scalar(in, out_stroke_id) ||
        !read_scalar(in, out_mesh_revision) ||
        !read_scalar(in, out_domain_revision) ||
        !read_scalar(in, out_base_commit_revision) ||
        !read_scalar(in, out_update_serial) ||
        !read_scalar(in, segment_count) ||
        !read_scalar(in, reserved) ||
        segment_count == 0u || segment_count > kGpuPaintWireDumpMaxSegments) {
        out_error = "invalid wire dump header";
        return false;
    }

    std::vector<GpuPaintPersistentHierarchyWorkingSegment> candidate;
    candidate.reserve(segment_count);
    for (uint32_t index = 0u; index < segment_count; ++index) {
        GpuPaintPersistentHierarchyWorkingSegment segment;
        in.read(reinterpret_cast<char*>(&segment.fixed_point),
                sizeof(segment.fixed_point));
        in.read(reinterpret_cast<char*>(&segment.coverage),
                sizeof(segment.coverage));
        uint32_t operation = 0u;
        if (version >= 2u && (!read_scalar(in, operation) ||
            operation > static_cast<uint32_t>(GpuPaintWorkingOperation::RegionCells)))
            return false;
        segment.operation = static_cast<GpuPaintWorkingOperation>(operation);
        uint32_t root_count = 0u;
        if (!in || !read_scalar(in, root_count) ||
            root_count > kGpuPaintWireDumpMaxRoots)
            return false;
        segment.roots.resize(root_count);
        if (version < 3u) {
            // Historical diagnostic dumps have the unchanged 48-byte prefix.
            // Zero-initialized tail means no clipping; never reinterpret their stride.
            for (auto& root : segment.roots)
                in.read(reinterpret_cast<char*>(&root), offsetof(GpuPaintSparseFixedPointRootGpuRecord, clip_a));
        } else if (root_count != 0u) {
            in.read(reinterpret_cast<char*>(segment.roots.data()),
                    static_cast<std::streamsize>(root_count *
                        sizeof(segment.roots.front())));
        }
        if (!in)
            return false;
        candidate.emplace_back(std::move(segment));
    }

    out_segments = std::move(candidate);
    out_error.clear();
    return true;
}

GpuPaintPersistentHierarchyWorkingStatus
gpu_paint_admit_persistent_hierarchy_working_wire(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t gpu_frontier_capacity,
    uint64_t scratch_budget_bytes,
    GpuPaintPersistentHierarchyWorkingReport& out_report)
{
    GpuPaintPersistentHierarchyWorkingReport report;
    report.segment_count = static_cast<uint32_t>(wire.segments.size());
    report.root_record_count = static_cast<uint32_t>(wire.roots.size());
    report.union_root_count = static_cast<uint32_t>(wire.initial_frontier_count());
    if (wire.abi_version != kGpuPaintPersistentHierarchyWorkingAbiVersion ||
        wire.segments.empty() || wire.roots.empty() || wire.initial_frontier_count() == 0u ||
        !wire.valid_initial_frontier_storage() ||
        wire.initial_frontier_count() > gpu_paint_working_union_limit(
            static_cast<GpuPaintWorkingOperation>(wire.segments.front().operation)) ||
        gpu_frontier_capacity == 0u ||
        gpu_frontier_capacity > kGpuPaintPersistentHierarchyWorkingMaxFrontier ||
        scratch_budget_bytes == 0u) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
        out_report = report;
        return report.status;
    }

    uint64_t bytes = 0u;
    if (!checked_bytes(wire.segments.size(), sizeof(wire.segments.front()), bytes) ||
        !checked_bytes(wire.roots.size(), sizeof(wire.roots.front()), bytes) ||
        !checked_bytes(static_cast<size_t>(gpu_frontier_capacity) * 2u,
                       sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord), bytes) ||
        !checked_add(sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord), bytes)) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::SizeOverflow;
        out_report = report;
        return report.status;
    }
    report.scratch_bytes = bytes;
    if (bytes > scratch_budget_bytes) {
        report.status = GpuPaintPersistentHierarchyWorkingStatus::AdmissionRejected;
        out_report = report;
        return report.status;
    }
    report.status = GpuPaintPersistentHierarchyWorkingStatus::Success;
    out_report = report;
    return report.status;
}

bool gpu_paint_persistent_hierarchy_working_wire_prefix_hash(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t segment_count,
    uint64_t& out_hash)
{
    if (wire.abi_version != kGpuPaintPersistentHierarchyWorkingAbiVersion ||
        !valid_target_state(wire.target_state) || segment_count == 0u ||
        segment_count > wire.segments.size())
        return false;

    // Segment count is deliberately appended after the payload. This keeps the
    // validated value prefix-specific while allowing the append path to retain
    // one rolling payload hash per completed segment.
    uint64_t candidate = wire_payload_hash_seed(wire.abi_version,
                                                wire.target_state);
    for (uint32_t index = 0u; index < segment_count; ++index) {
        const auto& descriptor = wire.segments[index];
        if (descriptor.root_count == 0u ||
            descriptor.root_offset > wire.roots.size() ||
            descriptor.root_count >
                wire.roots.size() - descriptor.root_offset)
            return false;
        hash_wire_segment_payload(candidate, descriptor,
            wire.roots.data() + descriptor.root_offset,
            descriptor.root_count);
    }
    hash_u32(candidate, segment_count);
    out_hash = candidate;
    return true;
}

bool gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t segment_count,
    uint64_t& out_hash)
{
    if (wire.abi_version != kGpuPaintPersistentHierarchyWorkingAbiVersion ||
        !valid_target_state(wire.target_state) || segment_count == 0u ||
        segment_count > wire.segments.size() ||
        wire.prefix_payload_hashes.size() != wire.segments.size())
        return false;

    uint64_t candidate = wire.prefix_payload_hashes[segment_count - 1u];
    hash_u32(candidate, segment_count);
    out_hash = candidate;
    return true;
}

bool gpu_paint_persistent_hierarchy_working_admit_peak_residency(
    uint64_t phase0_owner_bytes,
    uint64_t one_working_image_bytes,
    uint64_t ready_evidence_bytes,
    uint64_t candidate_evidence_bytes,
    uint64_t scratch_bytes,
    uint64_t budget_bytes,
    uint64_t& out_peak_bytes)
{
    uint64_t peak = phase0_owner_bytes;
    if (!checked_add(one_working_image_bytes, peak) ||
        !checked_add(one_working_image_bytes, peak) ||
        !checked_add(ready_evidence_bytes, peak) ||
        !checked_add(candidate_evidence_bytes, peak) ||
        !checked_add(scratch_bytes, peak)) {
        out_peak_bytes = 0u;
        return false;
    }
    out_peak_bytes = peak;
    return budget_bytes != 0u && peak <= budget_bytes;
}

} // namespace Slic3r::GUI
